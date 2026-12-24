import { CacheFileSource } from "../cache";
import { cacheConfigPages, cacheMajors } from "../constants";
import { FileParser, parse } from "../opdecoder";
import { posmod, trickleTasksTwoStep } from "../utils";
import { DecodeState, EncodeState } from "../opcode_reader";
import { clientscriptdata } from "../../generated/clientscriptdata";
import { clientscript } from "../../generated/clientscript";
import { Openrs2CacheSource } from "../cache/openrs2loader";
import * as fs from "fs/promises";
import { crc32, crc32addInt } from "../libs/crc32util";
import { params } from "../../generated/params";
import { ClientScriptOp, ImmediateType, StackConstants, StackDiff, StackInOut, StackList, StackType, namedClientScriptOps, variableSources, typeToPrimitive, getOpName, knownClientScriptOpNames, subtypes, dynamicOps, pushConstantIntOp, int32MathOps } from "./definitions";
import { rs3opnames } from "./opnames";
import { handlerOpSignatures } from "./generated_opsignatures";
import { dbtables } from "../../generated/dbtables";
import { reverseHashes } from "../libs/rshashnames";
import { CodeBlockNode, RawOpcodeNode, generateAst, parseClientScriptIm } from "./ast";
import { detectSubtypes as callibrateSubtypes } from "./subtypedetector";
import * as datastore from "idb-keyval";
import { loadParams } from "./util";


const detectableImmediates = ["byte", "int", "tribyte", "switch"] satisfies ImmediateType[];
const lastNonObfuscatedBuild = 668;
//bump whenever opcode recovery changes, so saved callibrations from an older build are not reused
const callibratorRevision = 4;
const firstModernOpsBuild = 751;

type OpreadInstance = {
    opcode: number,
    imm: number,
    imm_obj: ClientScriptOp["imm_obj"],
    immtype: ImmediateType
}

export type StackDiffEquation = {
    section: CodeBlockNode,
    unknowns: Set<OpcodeInfo>
}

//TODO move to file
let varInfoParser = new FileParser<{ type: number }>({
    "0x03": { "name": "type", "read": "ubyte" },
    "0x04": { "name": "0x04", "read": "ubyte" },
    "0x05": { "name": "0x05", "read": "ubyte" },//read by the client, in no var config yet
    "0x07": { "name": "0x07", "read": true },
    "0x08": { "name": "0x08", "read": true },// build ~948+ flag, 0 bytes (verified: all var configs parse clean)
    "0x09": { "name": "0x09", "read": true },//plugin client flag, 0 bytes (player var 13511)
    "0x6e": { "name": "0x6e", "read": "ushort" },
});

var varbitInfoParser = new FileParser<{ varid: number, bits: [number, number] }>({
    "0x01": { "name": "varid", "read": "utribyte" },//[8bit domain][16bit id] read as tribyte since thats also how we read pushvar/popvar imm
    "0x02": { "name": "bits", "read": ["tuple", "ubyte", "ubyte"] },
    "0x10": { "name": "0x10", "read": true }//build ~948+ flag, 0 bytes (verified: all 60988 varbit defs parse clean)
});

export class OpcodeInfo {
    scrambledid: number;
    id: number;
    possibleTypes: Set<ImmediateType>;
    type: ImmediateType | "unknown";
    //true when stackinfo comes from a hand-callibrated declaration instead of the
    //solver, the solver is not allowed to trim or replace a pinned signature
    pinned = false;
    stackinfo = new StackInOut();
    stackChangeConstraints = new Set<StackDiffEquation>();
    constructor(scrambledid: number, id: number, possibles: ImmediateType[]) {
        this.scrambledid = scrambledid;
        this.id = id;
        this.possibleTypes = new Set(possibles);
        if (possibles.length == 1) {
            this.type = possibles[0];
        } else {
            this.type = "unknown";
        }
    }
    static fromJson(json: ReturnType<OpcodeInfo["toJson"]>) {
        let r = new OpcodeInfo(json.scrambledid, json.id, json.type == "unknown" ? detectableImmediates : [json.type]);
        r.stackinfo = StackInOut.fromJson(json.stackinfo);
        return r;
    }
    toJson() {
        return {
            id: this.id,
            scrambledid: this.scrambledid,
            stackinfo: this.stackinfo.toJson(),
            type: this.type
        }
    }
}


export type ScriptCandidate = {
    id: number,
    scriptname: string,
    solutioncount: number,
    buf: Buffer,
    script: clientscriptdata,
    scriptcontents: clientscript | null,
    returnType: StackList | null,
    argtype: StackDiff | null,
    unknowns: Map<number, OpcodeInfo>,
    didmatch: boolean
};

type ReferenceScript = {
    id: number,
    scriptdata: clientscriptdata,
    scriptops: ClientScriptOp[]
}

type ReferenceCallibration = {
    buildnr: number,
    scripts: ReferenceScript[],
    decodedMappings: Map<number, OpcodeInfo>,
    opidcounter: number
};

export type ReadOpCallback = (state: DecodeState) => ClientScriptOp;

//only works for old caches before opcode obfuscation
function getClassicImmType(op: number) {
    //originally all <0x80 were ints
    //except several special cases
    let type: ImmediateType = "byte";
    if (op == namedClientScriptOps.pushstring) { type = "string"; }
    else if (op == namedClientScriptOps.pushlong) { type = "long"; }
    else if (op == namedClientScriptOps.return) { type = "byte"; }
    else if (op == 0x26) { type = "byte"; }
    else if (op == 0x27) { type = "byte"; }
    else if (op == 0x66) { type = "byte"; }
    else if (op < 0x80) { type = "int"; }
    return type;
}

function cannonicalOp(operation: ClientScriptOp, buildnr: number, immtype: ImmediateType) {
    let op = operation.opcode;
    let imm = operation.imm;
    let imm_obj = operation.imm_obj;
    if (op == namedClientScriptOps.pushint) {
        imm_obj = imm;
        op = namedClientScriptOps.pushconst;
        immtype = "switch";
        imm = 0;
    }
    if (op == namedClientScriptOps.pushlong) {
        imm_obj = imm_obj;
        op = namedClientScriptOps.pushconst;
        immtype = "switch";
        imm = 1;
    }
    if (op == namedClientScriptOps.pushstring) {
        imm_obj = imm_obj;
        op = namedClientScriptOps.pushconst;
        immtype = "switch";
        imm = 2;
    }
    if (buildnr < firstModernOpsBuild) {
        if (op == namedClientScriptOps.pushvar || op == namedClientScriptOps.popvar) {
            imm = (2 << 24) | (imm << 8);
        }
    }

    return { opcode: op, imm, imm_obj, immtype } as OpreadInstance;
}

function isOpEqual(a: OpreadInstance, b: OpreadInstance) {

    if (a.opcode != b.opcode) { return false; }
    if (a.imm != b.imm) {
        //imm is allowed to differ, as the value is not between 0-10 and is relatively near
        if (Math.sign(a.imm) != Math.sign(b.imm)) { return false; }
        if (a.imm >= 0 && a.imm < 10) { return false; }
        if (b.imm >= 0 && b.imm < 10) { return false; }
        if (Math.abs(a.imm - b.imm) > Math.max(a.imm + b.imm) / 2 * 0.2 + 10) { return false; }
    }
    if (typeof a.imm_obj != typeof b.imm_obj) { return false; }
    if (Array.isArray(a.imm_obj)) {
        if (!Array.isArray(b.imm_obj)) {
            return false;
        }
        //bigints are allowed to differ
    } else if (typeof a.imm_obj == "string") {
        //string are allowed to differ
    } else if (typeof a.imm_obj == "number") {
        //int value
        if (Math.abs(a.imm - b.imm) > Math.max(a.imm + b.imm) / 2 * 0.2 + 10) { return false; }
    } else if (a.imm_obj != b.imm_obj) {
        return false;
    }
    return true;
}

function parseImm(buf: Buffer, offset: number, type: ImmediateType) {
    let imm = 0;
    let imm_obj = null as ClientScriptOp["imm_obj"];
    if (type == "byte") {
        if (buf.length < offset + 1) { return null; }
        imm = buf.readUint8(offset);
        offset += 1;
    } else if (type == "int") {
        if (buf.length < offset + 4) { return null; }
        imm = buf.readInt32BE(offset);
        offset += 4;
    } else if (type == "tribyte") {
        if (buf.length < offset + 3) { return null; }
        imm = buf.readUintBE(offset, 3);
        offset += 3;
    } else if (type == "switch") {
        if (buf.length < offset + 1) { return null; }
        let subtype = buf.readUint8(offset++);
        imm = subtype;
        if (subtype == 0) {
            if (buf.length < offset + 4) { return null; }
            imm_obj = buf.readInt32BE(offset);
            offset += 4;
        } else if (subtype == 1) {
            if (buf.length < offset + 8) { return null; }
            imm_obj = [
                buf.readUint32BE(offset),
                buf.readUint32BE(offset + 4),
            ];
            offset += 8;
        } else if (subtype == 2) {
            let end = offset;
            while (true) {
                if (end == buf.length) { return null; }
                if (buf.readUInt8(end) == 0) { break; }
                end++;
            }
            imm_obj = buf.toString("latin1", offset, end);
            offset = end + 1;
        }
    } else if (type == "string") {
        let end = offset;
        while (true) {
            if (end == buf.length) { return null; }
            if (buf.readUInt8(end) == 0) { break; }
            end++;
        }
        imm_obj = buf.toString("latin1", offset, end);
        offset = end + 1;
    } else if (type == "long") {
        if (buf.length < offset + 8) { return null; }
        imm_obj = [
            buf.readUint32BE(offset),
            buf.readUint32BE(offset + 4),
        ];
        offset += 8;
    } else {
        throw new Error("unknown imm type");
    }
    return {
        imm,
        imm_obj,
        offset
    }
}

let referenceOpcodeDump: Promise<ReferenceCallibration> | null = null;
async function getReferenceOpcodeDump() {
    referenceOpcodeDump ??= (async () => {
        let rootcalli = await ClientscriptObfuscation.create(await Openrs2CacheSource.fromId(1383));//668 20 dec 2011
        let bounce1 = await ClientscriptObfuscation.create(await Openrs2CacheSource.fromId(1572));//932 16 oct 2023
        //add extra bounces when the gap is too large and non of the scripts match
        rootcalli.setNonObbedMappings();
        await bounce1.runCallibrationFrom(rootcalli.generateDump());
        return bounce1.generateDump();
    })();
    return referenceOpcodeDump;
}

// Hand callibrated op signatures. Two kinds of entries:
// - ops the game added (or re-typed) after the openrs2 reference caches: the
//   reference bounce can only resolve an op when it appears byte-identical inside a
//   matched reference script, anything newer falls through to a generated
//   unk<opidcounter> id (build-local, shifts every update)
// - stable-id ops whose signatures the stack count solver gets wrong or unstable,
//   typically because an unmodeled in/out pair cancels in every section total
// All identified by hand from render corpus analysis. Every entry is
// gated on witness scripts (live script ids known to use the op) so a future op-table
// shift can't silently apply a signature to the wrong op.
type HandCallibratedOp = {
    id: number,
    name: string,
    in: number[],//subtypes ids in push order, unknown_* for generic values
    out: number[],
    witnesses: number[]
};
const postReferenceOps: HandCallibratedOp[] = [

    //multi criteria db query family (classic ops 732-738, stable rsmv ids, named in
    //opnames.ts). Resultset handles flow through the int stack: FIND* ops produce a
    //handle from one criterion, COMBINE merges two handles, EXECUTE_COUNT consumes a
    //handle plus (packed sort column?, flag, -1, 0), returns the result count and
    //primes dbrow_findnext iteration (script19931 derives a clue number from the row's
    //position in the sorted results). The count solver can't derive the handle in/out
    //itself because they cancel in every stack total.
    { id: 10257, name: "DBQUERY_FIND_VALUE", in: [subtypes.unknown_int, subtypes.unknown_int, subtypes.unknown_int, subtypes.unknown_int], out: [subtypes.unknown_int], witnesses: [19931, 13406, 16022] },
    { id: 10649, name: "DBQUERY_EXECUTE_COUNT", in: [subtypes.unknown_int, subtypes.unknown_int, subtypes.unknown_int, subtypes.unknown_int, subtypes.unknown_int], out: [subtypes.unknown_int], witnesses: [19931, 16022, 18177] },
    //unary resultset transform, exact operation unknown (13406: FIND then this before a COMBINE)
    { id: 10404, name: "DBQUERY_NOT", in: [subtypes.unknown_int], out: [subtypes.unknown_int], witnesses: [13406, 16022, 18179] },
    { id: 10364, name: "DBQUERY_AND", in: [subtypes.unknown_int, subtypes.unknown_int], out: [subtypes.unknown_int], witnesses: [13406, 16022] },
    { id: 10385, name: "DBQUERY_FIND_STRING", in: [subtypes.unknown_int, subtypes.unknown_string, subtypes.unknown_int], out: [subtypes.unknown_int], witnesses: [18188, 18218, 20644] },
    //two packed columns of the same table plus an operator-like int, exact compare unknown
    { id: 10405, name: "DBQUERY_FILTER_FIELD_OP", in: [subtypes.unknown_int, subtypes.unknown_int, subtypes.unknown_int], out: [subtypes.unknown_int], witnesses: [13406, 18185, 18215] },

    //ops whose organic solution is unstable between callibration runs (one export
    //solved them, another degraded them), pinned at their render-corpus arity
    //OC_ICURSOR consumes the op text pushed by OC_IOP plus (obj, opindex)
    { id: 10560, name: "OC_ICURSOR", in: [subtypes.unknown_string, subtypes.unknown_int, subtypes.unknown_int], out: [], witnesses: [1520, 7031, 2833] },
    { id: 5405, name: "SPLINE_NEW", in: [subtypes.unknown_int, subtypes.unknown_int], out: [], witnesses: [2762, 2823, 2826] },
    { id: 5406, name: "SPLINE_ADDPOINT", in: [subtypes.unknown_int, subtypes.unknown_int, subtypes.unknown_int, subtypes.unknown_int, subtypes.unknown_int, subtypes.unknown_int, subtypes.unknown_int], out: [], witnesses: [2762, 2823, 2826] },
    { id: 10194, name: "IF_SETOPKEY", in: [subtypes.unknown_int, subtypes.unknown_int, subtypes.unknown_int, subtypes.component], out: [], witnesses: [20759, 19547, 20788] },
    { id: 10552, name: "IF_SETOPKEYRATE", in: [subtypes.unknown_int, subtypes.unknown_int, subtypes.unknown_int, subtypes.component], out: [], witnesses: [12920, 11970, 8771] },


    //stack() leak audit round, all shapes read off the render corpus.
    //pushes its int immediate, the count solver derived garbage for it (see also the
    //pushConstantIntOp handler in ast.ts which exposes the immediate as a constant)
    { id: 10574, name: "PUSH_CONSTANT_INT", in: [], out: [subtypes.unknown_int], witnesses: [19237, 4011, 18890] },
    //every call site pushes exactly (opindex, component)
    { id: 10193, name: "IF_SETOPKEYIGNOREHELD", in: [subtypes.unknown_int, subtypes.component], out: [], witnesses: [1309, 16019] },
    //classic filter triple: push public, push private, push trade, CHAT_SETFILTER
    { id: 5000, name: "CHAT_GETFILTER_PUBLIC", in: [], out: [subtypes.unknown_int], witnesses: [1089, 112, 11556] },
    { id: 5016, name: "CHAT_GETFILTER_TRADE", in: [], out: [subtypes.unknown_int], witnesses: [1089, 112, 11556] },
    { id: 5001, name: "CHAT_SETFILTER", in: [subtypes.unknown_int, subtypes.unknown_int, subtypes.unknown_int], out: [], witnesses: [1089, 112, 11556] },
    //world entry tuples, shapes from the destructuring assignments that consume them
    { id: 10485, name: "WORLDLIST_SPECIFIC", in: [subtypes.unknown_int], out: [subtypes.unknown_int, subtypes.unknown_string, subtypes.unknown_int, subtypes.unknown_string, subtypes.unknown_int, subtypes.unknown_int, subtypes.unknown_string], witnesses: [16861, 20334, 7421] },
    //takes a single spacing value, the second int this corpus guess claimed belongs to
    //CC_GRID_SETLAYOUTPARAMS which precedes it (binary dump, definitive for the grid op;
    //the dump's own row for this op is 1 int too but was left unadjudicated there)
    { id: 10353, name: "CC_SETCHILDSPACING", in: [subtypes.unknown_int], out: [], witnesses: [13934, 15945, 7925] },
    //fine coord math used by the camera cutscene scripts, coordfine rides the string
    //stack; MOVECOORD_FINE is NOT pinned, its arity is still ambiguous in the corpus
    { id: 10399, name: "COORDZ_FINE", in: [subtypes.unknown_string], out: [subtypes.unknown_int], witnesses: [3009, 3054] },
    { id: 10400, name: "COORDX_FINE", in: [subtypes.unknown_string], out: [subtypes.unknown_int], witnesses: [3009, 3054] },
    { id: 10402, name: "COORDY_FINE", in: [subtypes.unknown_string], out: [subtypes.unknown_int], witnesses: [3009, 3054] },
    { id: 10403, name: "COORD_GRIDTOFINE", in: [subtypes.unknown_int, subtypes.unknown_int], out: [subtypes.unknown_string], witnesses: [3009, 3054] },
    //the camera's position as a fine coord: its handler pushes one entry on the string stack
    { id: 10504, name: "CAM2_GETPOSITIONPOINT_POINT", in: [], out: [subtypes.coordfine], witnesses: [12451, 3010, 12443] },
    //a stub that fails ("unsupported in this client"); both callers push three ints and read a fine coord
    { id: 10795, name: "WORLDMAP_3DVIEW_GETCOORDFINE", in: [subtypes.unknown_int, subtypes.unknown_int, subtypes.unknown_int], out: [subtypes.coordfine], witnesses: [7951] },
    { id: 10395, name: "COS_DEG", in: [subtypes.unknown_int], out: [subtypes.unknown_int], witnesses: [3009, 7193] },
    { id: 10396, name: "SIN_DEG", in: [subtypes.unknown_int], out: [subtypes.unknown_int], witnesses: [3009, 7193] },
    //long tail arity pins, each shape read off consistent spill patterns at every
    //call site of the op in the render corpus
    { id: 10354, name: "CC_PANEL_SETISVERTICAL", in: [subtypes.unknown_int], out: [], witnesses: [10026, 10028, 15945] },
    //CC_GRID_SETLAYOUTPARAMS is deliberately absent, the binary dump proves it takes 3
    //ints (isVertical, cellX, cellY) where this corpus guess said 2
    { id: 10654, name: "SHOP_GETPRODUCTCOUNT", in: [subtypes.unknown_int], out: [subtypes.unknown_int], witnesses: [15727, 15729, 16140] },
    { id: 10601, name: "NOTIFICATIONS_ISLOCALSCHEDULED", in: [subtypes.unknown_int], out: [subtypes.boolean], witnesses: [3531, 17077, 11774] },
    { id: 10889, name: "CHATCAT_GETPHRASECOUNT", in: [subtypes.unknown_int], out: [subtypes.unknown_int], witnesses: [1062, 2433] },
    //(index, label) per option
    { id: 10849, name: "CC_RADIOGROUP_ADDOPTION", in: [subtypes.unknown_int, subtypes.unknown_string], out: [], witnesses: [15966] },
];

// An op the game added after the reference caches has no stable id: the calibrator numbers it in
// order of first use, and the number moves with every update. Such an op is named by the client's
// own code instead (setExeOpNames: the launcher reads the names out of the exe), and its
// signature is declared here under that name.
type NamedOpSignature = { name: string, in: number[], out: number[] };
const namedOpSignatures: NamedOpSignature[] = [
    //native text input: placeholder text, colour and transparency
    { name: "IF_INPUT_SETEMPTYTEXT", in: [subtypes.unknown_string, subtypes.unknown_int, subtypes.unknown_int, subtypes.component], out: [] },
    { name: "CC_INPUT_SETEMPTYTEXT", in: [subtypes.unknown_string, subtypes.unknown_int, subtypes.unknown_int], out: [] },
    { name: "IF_FOCUS", in: [subtypes.component], out: [] },
    { name: "CC_FOCUS", in: [], out: [] },
    { name: "MIN_LONG", in: [subtypes.unknown_long, subtypes.unknown_long], out: [subtypes.unknown_long] },
    { name: "SETBIT_LONG", in: [subtypes.unknown_long, subtypes.unknown_int], out: [subtypes.unknown_long] },
    { name: "CLEARBIT_LONG", in: [subtypes.unknown_long, subtypes.unknown_int], out: [subtypes.unknown_long] },
    { name: "SETBIT_RANGE", in: [subtypes.unknown_int, subtypes.unknown_int, subtypes.unknown_int], out: [subtypes.unknown_int] },
    { name: "CLEARBIT_RANGE", in: [subtypes.unknown_int, subtypes.unknown_int, subtypes.unknown_int], out: [subtypes.unknown_int] },
    { name: "TOSTRING_LONG", in: [subtypes.unknown_long, subtypes.unknown_int], out: [subtypes.unknown_string] },
    { name: "POP_LONG_DISCARD", in: [subtypes.unknown_long], out: [] },
    //db query handles ride the int stack
    { name: "DBQUERY_OR", in: [subtypes.unknown_int, subtypes.unknown_int], out: [subtypes.unknown_int] },
    { name: "DBQUERY_EXECUTE", in: [subtypes.unknown_int, subtypes.unknown_int, subtypes.unknown_int], out: [] },
    //world entry tuples, the leading int is the world id
    { name: "WORLDLIST_NEXT", in: [], out: [subtypes.unknown_int, subtypes.unknown_int, subtypes.unknown_string, subtypes.unknown_int, subtypes.unknown_string, subtypes.unknown_int, subtypes.unknown_int, subtypes.unknown_string] },
    { name: "WORLDLIST_START", in: [], out: [subtypes.unknown_int, subtypes.unknown_int, subtypes.unknown_string, subtypes.unknown_int, subtypes.unknown_string, subtypes.unknown_int, subtypes.unknown_int, subtypes.unknown_string] },
    //chat message details by uid
    { name: "CHAT_GETHISTORYEX_BYUID", in: [subtypes.unknown_int], out: [subtypes.unknown_int, subtypes.unknown_string, subtypes.unknown_int, subtypes.unknown_string, subtypes.unknown_string, subtypes.unknown_string, subtypes.unknown_string, subtypes.unknown_int, subtypes.unknown_string, subtypes.unknown_int, subtypes.unknown_int] },
    //clan channel and settings
    { name: "ACTIVECLANCHANNEL_FIND_AFFINED", in: [subtypes.unknown_int], out: [subtypes.boolean] },
    { name: "ACTIVECLANSETTINGS_FIND_AFFINED", in: [subtypes.unknown_int], out: [subtypes.boolean] },
    { name: "ACTIVECLANSETTINGS_GETAFFINEDEXTRAINFO", in: [subtypes.unknown_int, subtypes.unknown_int, subtypes.unknown_int], out: [subtypes.unknown_int] },
    { name: "ACTIVECLANSETTINGS_GETAFFINEDSLOT", in: [subtypes.unknown_string], out: [subtypes.unknown_int] },
    { name: "ACTIVECLANSETTINGS_GETAFFINEDRANK", in: [subtypes.unknown_int], out: [subtypes.unknown_int] },
    { name: "ACTIVECLANSETTINGS_GETAFFINEDDISPLAYNAME", in: [subtypes.unknown_int], out: [subtypes.unknown_string] },
    { name: "ACTIVECLANSETTINGS_GETBANNEDDISPLAYNAME", in: [subtypes.unknown_int], out: [subtypes.unknown_string] },
    { name: "ACTIVECLANCHANNEL_KICKUSER", in: [subtypes.unknown_int], out: [] },
    //the list entry's index, label and value, every caller discards what it returns
    { name: "CC_LIST_ADDENTRY", in: [subtypes.unknown_int, subtypes.unknown_string, subtypes.unknown_int], out: [subtypes.unknown_int] },
    { name: "IF_EXISTS", in: [subtypes.unknown_int, subtypes.unknown_int, subtypes.unknown_int], out: [subtypes.boolean] },
    { name: "SOUND_SYNTH_RATE", in: [subtypes.unknown_int, subtypes.unknown_int, subtypes.unknown_int, subtypes.unknown_int, subtypes.unknown_int, subtypes.unknown_int], out: [] },
    { name: "QUEST_GETMEMBERS", in: [subtypes.unknown_int], out: [subtypes.boolean] },
    { name: "FRIEND_GETWORLDNAME", in: [subtypes.unknown_int], out: [subtypes.unknown_string] },
    { name: "FORMAT_DATETIME_FROM_MINUTES", in: [subtypes.unknown_int], out: [subtypes.unknown_string] },
];

// Names the client's own code gives its ops, by client op number (the launcher's exe_opnames.json).
// `own`: the op's handler spells the name itself.
export type ExeOpName = { op: number, name: string, own?: boolean };
let exeOpNames: ExeOpName[] = [];
export function setExeOpNames(rows: ExeOpName[]) { exeOpNames = rows; }
// The label the launcher knows a nameless op's code by: the same code carries it in every build.
let exeOpLabels = new Map<number, string>();
export function setExeOpLabels(rows: { op: number, label: string }[]) { exeOpLabels = new Map(rows.map(q => [q.op, q.label])); }
export function exeOpNameOf(op: number) { return exeOpNames.find(q => q.op == op)?.name; }
// Operand width in bytes (1 or 4) of every op the client registers, by client op number: the
// client's script loader reads exactly that many, so it stands over the width guessed from usage.
// The loader reads the var and constant ops its own way, those keep their decoder types. The
// widths are the installed client's: the reference caches' builds number their ops differently.
let exeOpWidths = new Map<number, number>();
export function setExeOpWidths(rows: { op: number, width: number }[]) { exeOpWidths = new Map(rows.filter(q => q.width == 1 || q.width == 4).map(q => [q.op, q.width])); }
function exeWidthType(calli: ClientscriptObfuscation, scrambledid: number): ImmediateType | null {
    if (calli.source instanceof Openrs2CacheSource) { return null; }
    let w = exeOpWidths.get(scrambledid);
    return w == 4 ? "int" : w == 1 ? "byte" : null;
}
function applyExeOpWidths(calli: ClientscriptObfuscation) {
    if (exeOpWidths.size == 0 || calli.source instanceof Openrs2CacheSource) { return; }
    let own = new Set<number>([namedClientScriptOps.pushvar, namedClientScriptOps.popvar, namedClientScriptOps.pushvarbit, namedClientScriptOps.popvarbit, namedClientScriptOps.pushconst]);
    let changed = 0, same = 0;
    for (let op of calli.mappings.values()) {
        if (own.has(op.id) || op.type == "switch" || op.type == "tribyte") { continue; }
        let t = exeWidthType(calli, op.scrambledid);
        if (!t) { continue; }
        if (op.type == t) { same++; continue; }
        op.type = t;
        op.possibleTypes = new Set([t]);
        changed++;
    }
    console.log(`exe operand widths: ${changed} ops set, ${same} already so`);
}

// ids the reference caches fixed carry their names in opnames.ts, every id past them is numbered
// by this build's calibration alone
const firstBuildLocalOpId = Math.max(...Object.keys(rs3opnames).map(Number)) + 1;

function applyExeOpNames(calli: ClientscriptObfuscation) {
    //the names are the installed client's, a reference cache from the archive has other op numbers
    if (exeOpNames.length == 0 || calli.source instanceof Openrs2CacheSource) { return; }
    let core = new Set<number>(Object.values(namedClientScriptOps));
    //an op the decoder knows by id is bound from the scripts (rebindVarOps), which passes over
    //named ops: its name on a numbered op would keep it from ever being bound
    let corenames = new Set([...core].map(id => rs3opnames[id]).filter(q => q));
    let named = 0, same = 0, differ = 0;
    for (let row of exeOpNames) {
        let op = calli.mappings.get(row.op);
        if (!op || core.has(op.id) || corenames.has(row.name)) { continue; }
        let cur: string | undefined = knownClientScriptOpNames[op.id];
        if (cur == row.name) { same++; continue; }
        //a number in place of a name gives way to any name
        if (cur && /^(UNKNOWN_COMMAND_|unk)\d+$/.test(cur)) { cur = undefined; }
        //a name with lowercase letters is one the decoder and its readers know the op by
        if (cur && cur != cur.toUpperCase()) { continue; }
        if (!cur || op.id >= firstBuildLocalOpId || row.own) {
            //a handler that spells its own name outranks the name its scripts' usage suggested
            if (cur && op.id < firstBuildLocalOpId) { console.log(`exe op names: op ${row.op} (id ${op.id}) names itself ${row.name}, was ${cur}`); }
            knownClientScriptOpNames[op.id] = row.name;
            named++;
        } else {
            //a reference name against a name carried by code likeness: the reference name stands
            differ++;
        }
    }
    let sigs = new Map(namedOpSignatures.map(q => [q.name, q]));
    let pinned = 0;
    for (let op of calli.decodedMappings.values()) {
        if (op.id < firstBuildLocalOpId) { continue; }
        let decl = sigs.get(knownClientScriptOpNames[op.id]);
        if (!decl) { continue; }
        let sig = StackInOut.fromExact(decl.in, decl.out);
        if (!handlerAgrees(decl.name, sig)) { continue; }
        let shapeEqual = op.stackinfo.initializedthrough
            && op.stackinfo.in.getStackdiff().equals(sig.in.getStackdiff())
            && op.stackinfo.out.getStackdiff().equals(sig.out.getStackdiff());
        if (!shapeEqual) { op.stackinfo = sig; }
        op.pinned = true;
        pinned++;
    }
    console.log(`exe op names: ${named} ops named, ${same} already so, ${differ} kept their reference name, ${pinned} signatures pinned by name`);
}

function applyPostReferenceOps(calli: ClientscriptObfuscation, checkWitnesses: boolean) {
    for (let decl of postReferenceOps) {
        let op = calli.decodedMappings.get(decl.id);
        if (!op) { continue; }
        if (checkWitnesses) {
            let witnessed = decl.witnesses.some(id => calli.candidates.get(id)?.scriptcontents?.opcodedata.some(q => q.opcode == decl.id));
            if (!witnessed) {
                console.log(`hand-callibrated op ${decl.id} (${decl.name}) skipped, no witness script uses it`);
                continue;
            }
        }
        let sig = StackInOut.fromExact(decl.in, decl.out);
        knownClientScriptOpNames[decl.id] = decl.name;
        if (!handlerAgrees(decl.name, sig)) { continue; }
        //keep an equal already-loaded signature since it may carry solved exact types
        let shapeEqual = op.stackinfo.initializedthrough
            && op.stackinfo.in.getStackdiff().equals(sig.in.getStackdiff())
            && op.stackinfo.out.getStackdiff().equals(sig.out.getStackdiff());
        if (!shapeEqual) { op.stackinfo = sig; }
        op.pinned = true;
    }
}

// Signatures read from the code that runs each op (generated_opsignatures.ts), by op name. They
// fix how many values an op pops and pushes, but carry no ordering for mixed type signatures and
// no subtypes, so the hand callibrated tables, applied after them, may refine them. Where the
// counts differ the handler's stand.
function handlerSignature(name: string | undefined) {
    let q = name && Object.hasOwn(handlerOpSignatures, name) ? handlerOpSignatures[name] : null;
    return q && { in: new StackDiff(q[0], q[2], q[1]), out: new StackDiff(q[3], q[5], q[4]) };
}
function handlerAgrees(name: string, sig: StackInOut) {
    let handler = handlerSignature(name);
    if (!handler || (sig.in.getStackdiff().equals(handler.in) && sig.out.getStackdiff().equals(handler.out))) { return true; }
    console.log(`op ${name}: the declared signature does not match its handler, the handler's is used`);
    return false;
}

function applyHandlerSignatures(calli: ClientscriptObfuscation) {
    //ops whose stack effect is context dependent (immediate driven, vararg or resolved
    //from constants on the stack), rsmv models these per call site and a fixed
    //signature would be wrong
    let contextualOps = new Set<number>([...Object.values(namedClientScriptOps), ...dynamicOps, pushConstantIntOp]);

    let applied = 0, same = 0;
    for (let op of calli.decodedMappings.values()) {
        if (contextualOps.has(op.id)) { continue; }
        let sig = handlerSignature(knownClientScriptOpNames[op.id]) ?? handlerSignature(exeOpLabels.get(op.scrambledid));
        if (!sig) { continue; }
        op.pinned = true;
        //an equal signature already loaded may carry solved types and their order
        if (op.stackinfo.initializedthrough && op.stackinfo.in.getStackdiff().equals(sig.in) && op.stackinfo.out.getStackdiff().equals(sig.out)) { same++; continue; }
        op.stackinfo = new StackInOut(sig.in.getArglist(), sig.out.getArglist());
        applied++;
    }
    console.log(`handler signatures: ${applied} applied, ${same} already so`);
}

// The int math ops (plus, minus, intmul, intdiv) pop two ints and push one: their native
// handlers are the same few instructions on every build. The operant solver derives them
// from script usage and can settle on a wrong shape after an update (952-4 solved plus as
// one int in, nothing out, and every sum in the export broke), so pin them like the hook ops.
function applyMathOpSignatures(calli: ClientscriptObfuscation) {
    let wanted = new StackList(["int", "int"]).getStackdiff();
    let wantedOut = new StackList(["int"]).getStackdiff();
    for (let id of int32MathOps) {
        let op = calli.decodedMappings.get(id);
        if (!op) { continue; }
        let shapeEqual = op.stackinfo.initializedthrough
            && op.stackinfo.in.getStackdiff().equals(wanted)
            && op.stackinfo.out.getStackdiff().equals(wantedOut);
        if (!shapeEqual) { op.stackinfo = new StackInOut(new StackList(["int", "int"]), new StackList(["int"])); }
        op.pinned = true;
    }
}

// Signatures the previous update's callibration solved, for the ops copied from the reference dump
// (ids below its opidcounter, the same in every build). The organic solver trims an op's inputs
// when a section starts mid-expression, so an update can leave ops unsolved or short of arguments
// (952-4: 24 named ops, DATE_MINUTES_FROMRUNEDAY lost its argument). Gated like the ground truth
// table: the fresh solve has to agree with the previous one on 95% of the ops both solved.
const previousBuildMinAgreement = 0.95;
async function applyPreviousBuildSignatures(calli: ClientscriptObfuscation, refOpidLimit: number) {
    if (!fs.constants) { return 0; }
    let { opcodename } = await ClientscriptObfuscation.getSaveName(calli.source);
    let files = (await fs.readdir("cache").catch(() => [] as string[]))
        //a callibration of an earlier revision serves as well: only the reference ops' signatures are
        //taken from it, and a revision changes how the ops past them are named and typed
        .filter(f => f.startsWith(`opcodes-build${calli.source.getBuildNr()}r`) && f != opcodename);
    let best = "", bestTime = -1;
    for (let f of files) {
        let st = await fs.stat(`cache/${f}`).catch(() => null);
        if (st && st.mtimeMs > bestTime) { best = f; bestTime = st.mtimeMs; }
    }
    if (!best) { return 0; }
    let prev = JSON.parse(await fs.readFile(`cache/${best}`, "utf8"));
    let prevById = new Map<number, any>();
    for (let m of prev.mappings ?? []) {
        if (m.id >= refOpidLimit || !m.stackinfo?.initializedthrough || prevById.has(m.id)) { continue; }
        prevById.set(m.id, m.stackinfo);
    }
    let same = (a: StackInOut, b: StackInOut) => a.in.getStackdiff().equals(b.in.getStackdiff()) && a.out.getStackdiff().equals(b.out.getStackdiff());
    let checked = 0, agreed = 0;
    for (let op of calli.decodedMappings.values()) {
        let p = prevById.get(op.id);
        if (op.id >= refOpidLimit || !p || !op.stackinfo.initializedthrough) { continue; }
        checked++;
        if (same(op.stackinfo, StackInOut.fromJson(p))) { agreed++; }
    }
    if (checked < 100 || agreed / checked < previousBuildMinAgreement) {
        console.log(`previous build op signatures skipped (${best}: ${agreed}/${checked} solved ops agree)`);
        return 0;
    }
    let applied = 0;
    for (let op of calli.mappings.values()) {
        let p = prevById.get(op.id);
        if (op.id >= refOpidLimit || !p || op.pinned) { continue; }
        let sig = StackInOut.fromJson(p);
        if (op.stackinfo.initializedthrough && same(op.stackinfo, sig)) { continue; }
        op.stackinfo = sig;
        op.pinned = true;
        applied++;
    }
    console.log(`applied ${applied} previous build op signatures (${best}: ${agreed}/${checked} solved ops agree)`);
    return applied;
}

// All SETON* interface hook ops share one vm level signature, the script pushes the
// callback script id (int), the callback arguments and a type string ("iis"), which
// the ast layer models as an [int,vararg] pair, the IF_ variants additionally take
// the target component. Many hook ops only ever occur with type strings shorter than
// 3 chars which the operant solver refuses to disambiguate from plain string
// constants (unknownstack guard in ast.ts), leaving their signature unsolved and the
// decompiler emitting bare stack() lines around every such hook site. The signature
// is uniform so pin it for every named SETON op.
// The QUEUESCRIPT ops take the same callback after an int below it and push a long (the queued
// call's handle; every script discards it with POP_LONG_DISCARD).
const hookOpNamePattern = /^(CC|IF)_([A-Z0-9]+_)?SETON/;
const queueOpNamePattern = /^(CC|IF)_QUEUESCRIPT$/;
function applyHookOpSignatures(calli: ClientscriptObfuscation) {
    for (let op of calli.decodedMappings.values()) {
        let name = knownClientScriptOpNames[op.id];
        if (!name) { continue; }
        let queue = queueOpNamePattern.test(name);
        if (!queue && !hookOpNamePattern.test(name)) { continue; }
        let args: StackType[] = queue ? ["int", "int", "vararg"] : ["int", "vararg"];
        if (name.startsWith("IF_")) { args.push("int"); }//target component
        let outs: StackType[] = queue ? ["long"] : [];
        let wanted = new StackList(args).getStackdiff();
        let shapeEqual = op.stackinfo.initializedthrough
            && op.stackinfo.in.getStackdiff().equals(wanted)
            && op.stackinfo.out.getStackdiff().equals(new StackList(outs).getStackdiff());
        if (!shapeEqual) { op.stackinfo = new StackInOut(new StackList(args), new StackList(outs)); }
        op.pinned = true;
    }
}

// The client's opcode table shifts on every game update. The reference bounce can only bind an
// op when it appears byte-identical inside a matched reference script, so an update that touches
// the scripts using the varbit read/write ops leaves those two ops with build-local ids. Every
// consumer (codewriter, ast, extractmodule) tests the canonical ids by identity, so the ops lose
// their name, their type and their stack signature at once, every varbit access renders as
// unk<id>[imm]() and no variable name resolves.
//
// Recover them from the data rather than by pinning an id that shifts again next update: a varbit
// op's immediate is (varbit id << 8 | array index), so an op whose immediates all resolve to
// varbits this cache actually declares, at the volume varbit access has, can only be a varbit op.
// Read and write are told apart by the solved stack signature, so this runs after the operand
// solver. Nothing is rebound unless the evidence is unanimous.
const varbitRebindMinUses = 200;          // varbit access is the most common op in the corpus
const varbitRebindMinAgreement = 0.999;   // every immediate must name a declared varbit
function rebindVarOps(calli: ClientscriptObfuscation) {
    if (calli.varbitmeta.size == 0) { return; }
    if (calli.decodedMappings.has(namedClientScriptOps.pushvarbit)
        && calli.decodedMappings.has(namedClientScriptOps.popvarbit)) { return; }

    let uses = new Map<number, { total: number, valid: number }>();
    for (let cand of calli.candidates.values()) {
        let ops = cand.scriptcontents?.opcodedata;
        if (!ops) { continue; }
        for (let op of ops) {
            if (knownClientScriptOpNames[op.opcode]) { continue; }
            if (typeof op.imm != "number" || op.imm <= 0) { continue; }
            let e = uses.get(op.opcode);
            if (!e) { e = { total: 0, valid: 0 }; uses.set(op.opcode, e); }
            e.total++;
            if ((op.imm & 0xff) < 8 && calli.varbitmeta.has(op.imm >>> 8)) { e.valid++; }
        }
    }

    let push: OpcodeInfo | null = null, pop: OpcodeInfo | null = null;
    let pushuses = 0, popuses = 0;
    for (let [id, e] of uses) {
        if (e.total < varbitRebindMinUses || e.valid / e.total < varbitRebindMinAgreement) { continue; }
        let op = calli.decodedMappings.get(id);
        if (!op || !op.stackinfo.initializedthrough) { continue; }
        let sin = op.stackinfo.in.getStackdiff(), sout = op.stackinfo.out.getStackdiff();
        let isread = sin.equals(new StackDiff()) && sout.equals(new StackDiff(1, 0, 0, 0));
        let iswrite = sout.equals(new StackDiff()) && sin.equals(new StackDiff(1, 0, 0, 0));
        if (isread && e.total > pushuses) { push = op; pushuses = e.total; }
        if (iswrite && e.total > popuses) { pop = op; popuses = e.total; }
    }

    let rebind = (op: OpcodeInfo | null, target: number, label: string) => {
        if (!op) { return; }
        if (calli.decodedMappings.has(target)) {
            console.log(`${label} already bound, leaving generated op ${op.id} alone`);
            return;
        }
        console.log(`rebinding generated op ${op.id} to ${target} (${label})`);
        calli.decodedMappings.delete(op.id);
        op.id = target;
        calli.decodedMappings.set(target, op);
    };
    rebind(push, namedClientScriptOps.pushvarbit, "PUSH_VARBIT");
    rebind(pop, namedClientScriptOps.popvarbit, "POP_VARBIT");
}

export class ClientscriptObfuscation {
    mappings = new Map<number, OpcodeInfo>();
    decodedMappings = new Map<number, OpcodeInfo>();
    isNonObbedCache = false;
    candidatesLoaded = false;
    foundEncodings = false;
    foundParameters = false;
    foundSubtypes = false;
    opidcounter = 10000;
    source: CacheFileSource;
    dbtables = new Map<number, dbtables>();
    varmeta: Map<number, { name: string, maxid: number, vars: Map<number, typeof varInfoParser extends FileParser<infer T> ? T : never> }> = new Map();
    varbitmeta: Map<number, typeof varbitInfoParser extends FileParser<infer T> ? T : never> = new Map();
    parammeta = new Map<number, params>();
    gamelogevents = new Map<number, number[]>();
    scriptargs = new Map<number, { scriptname: string, stack: StackInOut }>();
    candidates = new Map<number, ScriptCandidate>();

    static async fromJson(source: CacheFileSource, deobjson: ReturnType<ClientscriptObfuscation["toJson"]>, scriptjson: null | ReturnType<ClientscriptObfuscation["getScriptJson"]>) {
        if (deobjson.buildnr != source.getBuildNr()) {
            throw new Error("build numbers of json deob and loaded cache don't match");
        }
        let r = new ClientscriptObfuscation(source);
        for (let opjson of deobjson.mappings) {
            let op = OpcodeInfo.fromJson(opjson);
            r.mappings.set(op.scrambledid, op);
            //several scrambled opcodes can decode to the same op id, only the instance
            //the ast layer referenced got its stack solved during callibration, make
            //sure that one wins here instead of whichever the json lists last
            let prev = r.decodedMappings.get(op.id);
            if (!prev || (!prev.stackinfo.initializedthrough && op.stackinfo.initializedthrough)) {
                r.decodedMappings.set(op.id, op);
            }
        }
        r.opidcounter = deobjson.opidcounter;
        r.foundEncodings = true;
        applyExeOpWidths(r);
        //saved callibrations don't carry op names and may predate the hand-callibrated
        //declarations, witnesses can't be checked here since candidates aren't loaded
        applyExeOpNames(r);
        applyHandlerSignatures(r);
        applyPostReferenceOps(r, false);
        applyHookOpSignatures(r);
        applyMathOpSignatures(r);
        await r.preloadData();
        if (scriptjson) {
            r.scriptargs = new Map(scriptjson.scriptargs.map(v => {
                return [v.id, {
                    scriptname: v.scriptname ?? "",
                    stack: StackInOut.fromJson(v.stack)
                }];
            }));
        } else {
            await r.loadCandidates();
            r.parseCandidateContents();
            //a cached callibration can predate this recovery, so run it here too
            rebindVarOps(r);
            try {
                callibrateSubtypes(r, r.candidates);//TODO is this needed?
            } catch (e) {
                console.log("subtype callibration failed, types info might not be accurate");
            }
            // A game update shifts the script-index hash while the opcode table still
            // matches, landing here every run. Without the script-args snapshot each
            // decompile re-derives callee signatures (~1000x slower overall), so persist
            // the recalibrated state under the CURRENT names to self-heal (2026-08-03).
            await r.save();
        }
        return r;
    }

    toJson() {
        let r = {
            buildnr: this.source.getBuildNr(),
            mappings: [...this.mappings.values()].map(v => v.toJson()),
            opidcounter: this.opidcounter,
        }
        return r;
    }
    getScriptJson() {
        let r = {
            scriptargs: [...this.scriptargs].map(([k, v]) => ({ id: k, scriptname: v.scriptname, stack: v.stack.toJson() }))
        };
        return r;
    }

    static async getSaveName(source: CacheFileSource) {
        let index = await source.getCacheIndex(cacheMajors.clientscript);
        let firstindex = index.find(q => q);//[0] might be undefined
        if (!firstindex) { throw new Error("cache has no clientscripts"); }
        let firstscript = await source.getFileById(firstindex.major, firstindex.minor);
        let crc = crc32(firstscript);
        let scripthash = 0;
        for (let i = 0; i < index.length; i++) {
            if (!index[i]) { continue; }
            scripthash = crc32addInt(index[i].crc, scripthash)
        }
        return {
            //callibratorRevision is part of the key so a decoder fix invalidates callibrations
            //saved by an older build of this tool, which would otherwise be reused forever
            opcodename: `opcodes-build${source.getBuildNr()}r${callibratorRevision}-${crc}.json`,
            scriptname: `scripts-build${source.getBuildNr()}-${scripthash}.json`
        }
    }

    async save() {
        let { opcodename, scriptname } = await ClientscriptObfuscation.getSaveName(this.source);
        let filedata = JSON.stringify(this.toJson());
        let scriptfiledata = JSON.stringify(this.getScriptJson());
        if (fs.constants) {
            await fs.mkdir("cache", { recursive: true });
            await fs.writeFile(`cache/${opcodename}`, filedata);
            await fs.writeFile(`cache/${scriptname}`, scriptfiledata);
        } else if (datastore.set) {
            await datastore.set(opcodename, filedata);
            await datastore.set(scriptname, scriptfiledata);
        } else {
            console.log(`did not save cs2 callibration since there is no fs and no browser indexeddb`);
        }
    }

    private constructor(source: CacheFileSource) {
        this.source = source;
    }

    static async create(source: CacheFileSource, nocached = false) {
        //TODO merge fromjson and runautocallibrate into this to untangle weird logic and double-loading
        if (!nocached) {
            try {
                let { opcodename, scriptname } = await this.getSaveName(source);
                let file: string | undefined = undefined;
                let scriptfile: string | undefined = undefined;
                if (fs.constants) {
                    file = await fs.readFile(`cache/${opcodename}`, "utf8");
                    scriptfile = await fs.readFile(`cache/${scriptname}`, "utf8").catch(() => undefined);
                } else if (datastore.get) {
                    file = await datastore.get(opcodename);
                    scriptfile = await datastore.get(scriptname).catch(() => undefined);
                }
                if (file) {
                    let json = JSON.parse(file);
                    let scriptjson = (scriptfile ? JSON.parse(scriptfile) : null);
                    // await so a failed load falls through to the fresh-callibration
                    // fallback below instead of rejecting create() itself
                    return await this.fromJson(source, json, scriptjson);
                }
            } catch { }
        }
        let res = new ClientscriptObfuscation(source);
        globalThis.deob = res;//TODO remove
        await res.preloadData();
        await res.loadCandidates();
        return res;
    }

    declareOp(rawopid: number, types: ImmediateType[]) {
        let op = new OpcodeInfo(rawopid, this.opidcounter++, types);
        if (this.mappings.has(rawopid)) { throw new Error("op already exists"); }
        if (this.decodedMappings.has(op.id)) { throw new Error("allocated op id alerady exists"); }
        this.mappings.set(rawopid, op);
        this.decodedMappings.set(op.id, op);
        return op;
    }

    async preloadData() {
        let loadVars = async (subid: number) => {
            let archieve = await this.source.getArchiveById(cacheMajors.config, subid);
            let last = archieve.at(-1)?.fileid ?? 0;
            return { last, vars: new Map(archieve.map(q => [q.fileid, varInfoParser.read(q.buffer, this.source)])) };
        }

        let dbtables = await this.source.getArchiveById(cacheMajors.config, cacheConfigPages.dbtables);
        this.dbtables = new Map(dbtables.map(q => [q.fileid, parse.dbtables.read(q.buffer, this.source)]));

        //only tested on current 932 caches
        if (this.source.getBuildNr() > 900) {
            this.varmeta = new Map(await Promise.all(Object.entries(variableSources).map(async q => {
                let vardata = await loadVars(q[1].index);
                return [q[1].key, { name: q[0], vars: vardata.vars, maxid: vardata.last }] as const;
            })));

            let varbitarchieve = await this.source.getArchiveById(cacheMajors.config, cacheConfigPages.varbits);
            this.varbitmeta = new Map(varbitarchieve.map(q => [q.fileid, varbitInfoParser.read(q.buffer, this.source)]));

            this.parammeta = await loadParams(this.source);

            //an event is a list of 0x67 + type id (smart) entries ended by 0; GAMELOGEVENT
            //takes one argument of each type, then the event id
            let events = await this.source.getArchiveById(cacheMajors.config, cacheConfigPages.gamelogevents).catch(() => []);
            this.gamelogevents = new Map();
            for (let file of events) {
                let b = file.buffer, types: number[] = [], i = 0;
                while (i < b.length && b[i] == 0x67 && i + 1 < b.length) {
                    let t = b[i + 1];
                    if (t >= 0x80) { t = ((t << 8) | b[i + 2]) - 0x8000; i += 3; } else { i += 2; }
                    types.push(t);
                }
                if (i == b.length - 1 && b[i] == 0) { this.gamelogevents.set(file.fileid, types); }
            }
        }
    }
    async loadCandidates(idstart = 0, idend = 0xffffff) {
        let index = await this.source.getCacheIndex(cacheMajors.clientscript);
        this.candidates.clear();
        let source = this.source;
        await trickleTasksTwoStep(10, function* () {
            for (let entry of index) {
                if (!entry) { continue; }
                if (entry.minor < idstart || entry.minor > idend) { continue; }
                yield source.getFile(entry.major, entry.minor, entry.crc).then<ScriptCandidate>(buf => ({
                    id: entry.minor,
                    scriptname: reverseHashes.get(index[entry.minor].name!) ?? "",
                    solutioncount: 0,
                    buf,
                    script: parse.clientscriptdata.read(buf, source),
                    scriptcontents: null,
                    argtype: null,
                    returnType: null,
                    unknowns: new Map(),
                    didmatch: false
                }));
            }
        }, q => this.candidates.set(q.id, q));
        this.candidatesLoaded = true;
    }
    parseCandidateContents() {
        if (!this.candidatesLoaded) { throw new Error("candidates not loaded"); }
        if (!this.foundEncodings) { throw new Error("can't parse candidates because op encodings are not yet callibrated"); }
        for (let cand of this.candidates.values()) {
            try {
                cand.scriptcontents ??= parse.clientscript.read(cand.buf, this.source, { clientScriptDeob: this });
            } catch (e) { }

            if (!cand.scriptcontents) { continue; }
            cand.returnType = getReturnType(this, cand.scriptcontents.opcodedata);
            cand.argtype = getArgType(cand.script);
            this.scriptargs.set(cand.id, {
                scriptname: cand.scriptname,
                stack: new StackInOut(
                    cand.argtype.getArglist(),
                    //need to get rid of known stack order here since the runescript compiler doesn't adhere to it
                    //known cases:
                    // pop_intstring_discard order seems to not care about order
                    cand.returnType.toStackDiff().getArglist()
                )
            });
        }
    }

    generateDump() {
        let cands = this.candidates;
        let scripts: ReferenceScript[] = [];
        this.parseCandidateContents();
        for (let cand of cands.values()) {
            if (cand.scriptcontents) {
                scripts.push({ id: cand.id, scriptdata: cand.script, scriptops: cand.scriptcontents.opcodedata });
            }
        }
        console.log(`dumped ${scripts.length} /${cands.size} scripts`);
        return {
            buildnr: this.source.getBuildNr(),
            scripts,
            decodedMappings: this.decodedMappings,
            opidcounter: this.opidcounter
        } satisfies ReferenceCallibration;
    }
    async runAutoCallibrate(source: CacheFileSource) {
        if (source.getBuildNr() <= lastNonObfuscatedBuild) {
            this.setNonObbedMappings();
        } else if (!this.foundEncodings) {
            let ref = await getReferenceOpcodeDump();
            await this.runCallibrationFrom(ref);
        }
    }
    async runCallibrationFrom(refscript: ReferenceCallibration) {
        console.log(`callibrating buildnr ${this.source.getBuildNr()}`);
        copyOpcodesFrom(this, refscript);
        findOpcodeImmidiates(this);
        applyExeOpWidths(this);
        this.parseCandidateContents();
        //pin known signatures before operant solving, both to name the ops and to stop
        //their unknown signatures from poisoning neighbouring ops that share stack
        //equations with them. the handlers' first, hand callibration refines them
        applyExeOpNames(this);
        applyHandlerSignatures(this);
        applyPostReferenceOps(this, true);
        applyHookOpSignatures(this);
        applyMathOpSignatures(this);
        callibrateOperants(this, this.candidates);
        // todo, somehow a extra runs still finds new types, these should have been caught in the first run
        callibrateOperants(this, this.candidates);
        callibrateOperants(this, this.candidates);
        callibrateOperants(this, this.candidates);
        await applyPreviousBuildSignatures(this, refscript.opidcounter);
        //the varbit ops must carry their canonical ids before subtypes are solved, the solver
        //keys on those ids
        rebindVarOps(this);
        try {
            callibrateSubtypes(this, this.candidates);
        } catch (e) {
            console.log("subtype callibration failed, types info might not be accurate");
        }
    }
    // don't want them to be methods, use this to expose them to console
    findOpcodeImmidiates = findOpcodeImmidiates;
    callibrateOperants = callibrateOperants;
    callibrateSubtypes = callibrateSubtypes;
    setNonObbedMappings() {
        this.foundEncodings = true;
        this.isNonObbedCache = true;
    }
    writeOpCode = (state: EncodeState, v: unknown) => {
        if (!this.foundEncodings) { throw new Error("clientscript deob not callibrated yet"); }
        if (typeof v != "object" || !v) { throw new Error("opcode is expected to be an object"); }
        if (!("opcode" in v) || typeof v.opcode != "number") { throw new Error("opcode prop expectec"); }
        if (!("imm" in v) || typeof v.imm != "number") { throw new Error("imm prop expected"); }
        let op = this.getNamedOp(v.opcode);
        state.buffer.writeUint16BE(op.scrambledid, state.scan);
        state.scan += 2;
        if (op.type == "byte") {
            state.buffer.writeUint8(v.imm, state.scan);
            state.scan++;
        } else if (op.type == "int") {
            state.buffer.writeInt32BE(v.imm, state.scan);
            state.scan += 4;
        } else if (op.type == "tribyte") {
            state.buffer.writeUIntBE(v.imm, state.scan, 3);
            state.scan += 3;
        } else if (op.type == "switch") {
            if (!("imm_obj" in v)) { throw new Error("imm_obj prop expected"); }
            state.buffer.writeUInt8(v.imm, state.scan);
            state.scan++;
            if (v.imm == 0) {
                if (typeof v.imm_obj != "number") { throw new Error("int expected"); }
                state.buffer.writeInt32BE(v.imm_obj, state.scan);
                state.scan += 4;
            } else if (v.imm == 1) {
                if (!Array.isArray(v.imm_obj) || v.imm_obj.length != 2 || typeof v.imm_obj[0] != "number" || typeof v.imm_obj[1] != "number") { throw new Error("array with 2 ints expected"); }
                state.buffer.writeUInt32BE(v.imm_obj[0], state.scan + 0);
                state.buffer.writeUInt32BE(v.imm_obj[0], state.scan + 4);
                state.scan += 8;
            } else if (v.imm == 2) {
                if (typeof v.imm_obj != "string") { throw new Error("string expected"); }
                state.buffer.write(v.imm_obj, state.scan, "latin1");
                state.scan += v.imm_obj.length;
                state.buffer.writeUint8(0, state.scan);
                state.scan++;
            } else {
                throw new Error("unknown switch imm type " + v.imm);
            }
        } else {
            throw new Error("op type write not implemented " + op.type);
        }
    }
    readOpcode: ReadOpCallback = (state: DecodeState) => {
        if (!this.foundEncodings) { throw new Error("clientscript deob not callibrated yet"); }
        let opcode = state.buffer.readUint16BE(state.scan);
        state.scan += 2;
        let res = this.mappings.get(opcode);
        if (!res || res.type == "unknown") {
            if (this.isNonObbedCache) {
                res = new OpcodeInfo(opcode, opcode, [getClassicImmType(opcode)]);
                this.mappings.set(opcode, res);
                this.decodedMappings.set(opcode, res);
            } else {
                let known = exeWidthType(this, opcode);
                let type: ImmediateType = known ?? "byte";
                if (res) {
                    res.type = type;
                    res.possibleTypes = new Set([type]);
                } else {
                    res = this.declareOp(opcode, [type]);
                }
                if (!known) { console.log(`op type not resolved: 0x${opcode.toString(16)} (opid:${res.id}), guessing imm type byte`); }
            }
        }

        let imm = parseImm(state.buffer, state.scan, res.type as ImmediateType);
        if (!imm) { throw new Error("failed to read immidiate"); }
        state.scan = imm.offset;

        let opname = getOpName(res.id);

        return { opcode: res.id, imm: imm.imm, imm_obj: imm.imm_obj, opname } satisfies ClientScriptOp;
    }
    getClientVarMeta(varint: number) {
        let groupid = (varint >> 24) & 0xff;
        let varid = (varint >> 8) & 0xffff;
        let group = this.varmeta.get(groupid);
        let varmeta = group?.vars.get(varid);
        if (!group || !varmeta) { return null; }
        let fulltype = varmeta.type;
        let type = typeToPrimitive(fulltype);
        return { name: group.name, varid, type, fulltype };
    }
    getNamedOp(id: number) {
        let opinfo = this.decodedMappings.get(id);
        if (!opinfo) { throw new Error(`op with named id ${id} not found`); }
        return opinfo;
    }
}

function copyOpcodesFrom(deob: ClientscriptObfuscation, refcalli: ReferenceCallibration) {
    let candidates = deob.candidates;
    let newbuildnr = deob.source.getBuildNr();

    deob.opidcounter = refcalli.opidcounter;
    let testCandidate = (cand: ScriptCandidate, refops: ClientScriptOp[]) => {
        if (cand.script.instructioncount != refops.length) {
            return false;
        }
        let unconfirmed = new Map<number, OpreadInstance>();
        let offset = 0;
        let buf = cand.script.opcodedata;
        for (let i = 0; i < cand.script.instructioncount; i++) {
            let refopinfo = refcalli.decodedMappings.get(refops[i].opcode);
            if (!refopinfo || refopinfo.type == "unknown") { return false; }
            let refop = cannonicalOp(refops[i], refcalli.buildnr, refopinfo.type);

            if (buf.byteLength < offset + 2) { return false; }
            let opid = buf.readUint16BE(offset);
            offset += 2;
            let imm = parseImm(buf, offset, refop.immtype);
            if (!imm) { return false; }
            offset = imm.offset;
            let op: ClientScriptOp = { opcode: refop.opcode, imm: imm.imm, imm_obj: imm.imm_obj };
            if (!isOpEqual(cannonicalOp(op, newbuildnr, refop.immtype), refop)) { return false; }
            unconfirmed.set(opid, refop);
        }
        if (offset != buf.byteLength) {
            return false;
        }
        cand.didmatch = true;
        for (let [k, v] of unconfirmed) {
            let info = new OpcodeInfo(k, v.opcode, [v.immtype]);
            deob.mappings.set(k, info);
            deob.decodedMappings.set(v.opcode, info);
        }
        return true;
    }

    for (let [index, ref] of refcalli.scripts.entries()) {
        let cand = candidates.get(ref.id);
        if (!cand) { continue; }
        testCandidate(cand, ref.scriptops);
    }
    deob.opidcounter = refcalli.opidcounter;
    console.log(`copied ${deob.mappings.size} opcodes from reference cache, idcount:${deob.opidcounter}`);
}

function findOpcodeImmidiates(calli: ClientscriptObfuscation) {
    let switchcompleted = false;
    let tribytecompleted = false;

    function* tryMakeOp(script: clientscriptdata, offset: number, parent: ScriptState | null, opsleft: number) {
        if (opsleft == -1) { return; }
        if (script.opcodedata.length < offset + 2) { return; }
        let opid = script.opcodedata.readUint16BE(offset);
        //TODO does this assumption hold that opcode 0 can't exist in scrambled caches? 
        //TODO it doesn't hold, but still results in good parsing??
        if (opid == 0) { return; }
        offset += 2;
        let previoustheory = parent;
        while (previoustheory) {
            if (previoustheory.opid == opid) { break; }
            previoustheory = previoustheory.parent;
        }
        let op = calli.mappings.get(opid);
        let options = (previoustheory ? [previoustheory.type] : op ? [...op.possibleTypes] : detectableImmediates);
        for (let type of options) {
            if (type == "switch" && switchcompleted && (!op || op.type == "unknown")) { continue; }
            if (type == "tribyte" && tribytecompleted && (!op || op.type == "unknown")) { continue; }
            let imm = parseImm(script.opcodedata, offset, type);
            if (!imm) { continue; }
            yield new ScriptState(script, opid, imm.offset, type, parent, opsleft);
        }
    }

    class ScriptState {
        script: clientscriptdata;
        endoffset: number;
        opsleft: number;
        opid: number;
        type: ImmediateType;
        children: ScriptState[] = [];
        parent: ScriptState | null;
        constructor(script: clientscriptdata, opid: number, endoffset: number, type: ImmediateType, parent: ScriptState | null, opsleft: number) {
            this.script = script;
            this.opid = opid;
            this.endoffset = endoffset;
            this.type = type;
            this.parent = parent;
            this.opsleft = opsleft;
        }
    }

    //copy array since the rest of the code wants it in id order
    let candidates = [...calli.candidates.values()];
    candidates.sort((a, b) => a.script.instructioncount - b.script.instructioncount || a.script.opcodedata.length - b.script.opcodedata.length);

    let runtheories = (cand: ScriptCandidate, chained: (ScriptState | null)[]) => {
        let statesa: ScriptState[] = [];
        let statesb: ScriptState[] = [];
        let solutions: ScriptState[] = [];
        let totalstates = 0;

        //breath first search by alternating two lists
        for (let prev of chained) {
            statesa.push(...tryMakeOp(cand.script, 0, prev, cand.script.instructioncount - 1));
        }
        let bailed = false;
        while (statesa.length != 0) {
            if (statesa.length > 1000) {
                bailed = true;
                break;
            }
            totalstates += statesa.length;
            let sub: ScriptState | undefined = undefined;
            while (sub = statesa.pop()) {
                if (sub.opsleft == 0 && sub.endoffset == sub.script.opcodedata.byteLength) {
                    solutions.push(sub);
                } else {
                    statesb.push(...tryMakeOp(cand.script, sub.endoffset, sub, sub.opsleft - 1));
                }
            }
            totalstates += statesb.length;
            while (sub = statesb.pop()) {
                if (sub.opsleft == 0 && sub.endoffset == sub.script.opcodedata.byteLength) {
                    solutions.push(sub);
                } else {
                    statesa.push(...tryMakeOp(cand.script, sub.endoffset, sub, sub.opsleft - 1));
                }
            }
        }

        return (bailed ? null : solutions);
    }

    let evaluateSolution = (updateCandidate: ScriptCandidate | null, solutions: ScriptState[], maxsols = 10) => {
        let infocount = 0;
        if (solutions.length <= maxsols) {
            let row = solutions;
            updateCandidate?.unknowns.clear();
            while (row.length != 0) {
                let nextrow: ScriptState[] = [];
                let opid = row[0].opid;
                let types = new Set<ImmediateType>();
                let matched = true;
                for (let sol of row) {
                    if (sol.opid == opid) { types.add(sol.type); }
                    else { matched = false; }
                    if (sol.parent) { nextrow.push(sol.parent); }
                    row = nextrow;
                }
                if (matched) {
                    let op = calli.mappings.get(opid);
                    if (!op) {
                        op = calli.declareOp(opid, detectableImmediates);
                    }
                    for (let t of op.possibleTypes) {
                        if (!types.has(t)) {
                            op.possibleTypes.delete(t);
                            infocount++;
                        }
                    }
                    if (op.possibleTypes.size == 1 && op.type == "unknown") {
                        op.type = op.possibleTypes.values().next().value;
                    }
                    if (op.type == "unknown" && updateCandidate) {
                        updateCandidate.unknowns.set(op.id, op);
                    }
                }
            }
        }
        if (updateCandidate) {
            updateCandidate.solutioncount = solutions.length;
        }
        return infocount;
    }

    let runfixedaddition = () => {
        for (let limit of [10, 10, 10, 20, 30, 40, 50, 100, 1e10, 1e10, 1e10, 1e10]) {
            for (let cand of candidates) {
                if (cand.solutioncount == 1) { continue; }
                if (cand.script.instructioncount > limit) { break; }

                //TODO very wasteful n^2 going on here, take it out of loop?
                let nswitch = 0;
                let ntribyte = 0;
                for (let op of calli.mappings.values()) {
                    if (op.type == "switch") { nswitch++; }
                    if (op.type == "tribyte") { ntribyte++; }
                }
                if (!switchcompleted && nswitch == 1) { switchcompleted = true; console.log("switch completed"); }
                if (!tribytecompleted && ntribyte == 2) { tribytecompleted = true; console.log("tribyte completed"); }
                if (nswitch > 1) { throw new Error(""); }
                if (ntribyte > 2) { throw new Error(""); }

                let solutions = runtheories(cand, [null]);
                if (solutions) {
                    evaluateSolution(cand, solutions);
                }
            }

            let combinable = candidates
                .filter(q => q.unknowns.size >= 1)
                .sort((a, b) => a.unknowns.size - b.unknowns.size || firstKey(a.unknowns) - firstKey(b.unknowns));

            let run = () => {
                if (index == lastindex + 1) { return; }
                let solutions: ScriptState[] | null = null;
                for (let i = lastindex; i < index; i++) {
                    let cand = combinable[i];
                    let res = runtheories(cand, solutions ?? [null]);
                    if (!res) { return; }
                    solutions = res;
                }
                if (solutions) {
                    evaluateSolution(null, solutions);
                }
            }

            let lastkey = -1;
            let lastindex = -1;
            let index = 0;
            for (; index < combinable.length; index++) {
                let cand = combinable[index];
                let key = firstKey(cand.unknowns);
                if (key != lastkey) {
                    run();
                    lastkey = key;
                    lastindex = index;
                }
            }
            run();

            console.log(limit, calli.mappings.size);
        }
    }

    runfixedaddition();
    // console.log([...mappings].sort((a, b) => a[0] - b[0]).map(q => [q[0].toString(16), [...q[1].possibleTypes].join(",")]));


    calli.foundEncodings = true;

    //TODO return values are obsolete
    return {
        test(id: number) {
            let cand = candidates.find(q => q.id == id)!
            runtheories(cand, [null]);
        },
        getop(opid: number) {
            let cands = candidates.filter(q => q.unknowns.has(opid));
            return cands;
        },
        candidates,
        runtheories,
        evaluateSolution,
        testCascade(ipop: number) {
            let target = [ipop];
            outerloop: while (true) {
                let cands = candidates.filter(q => target.some(w => q.unknowns.has(w)));
                console.log(cands);
                let sols: ScriptState[] | null = null;
                for (let cand of cands) {
                    sols = runtheories(cand, sols ?? [null]);
                    if (!sols) {
                        return "too many states";
                    }
                }
                console.log(sols);
                let changecount = evaluateSolution(null, sols!, 500);
                if (changecount != 0) {
                    return changecount;
                }
                for (let cand of cands) {
                    for (let unk of cand.unknowns.keys()) {
                        if (!target.includes(unk)) {
                            target.push(unk);
                            continue outerloop;
                        }
                    }
                }
                return "could not expand problem further";
            }
        }
    }
}

function callibrateOperants(calli: ClientscriptObfuscation, candidates: Map<number, ScriptCandidate>) {
    //TODO merge with previous loop?
    let allsections: CodeBlockNode[] = [];
    for (let cand of candidates.values()) {
        if (!cand.scriptcontents) { continue }
        let { sections } = generateAst(calli, cand.script, cand.scriptcontents.opcodedata, cand.id);
        allsections.push(...sections);
    }
    allsections.sort((a, b) => a.children.length - b.children.length);
    globalThis.allsections = allsections;//TODO remove

    let testSection = (eq: StackDiffEquation) => {
        let { section, unknowns } = eq;

        //scan through the ops from front to back
        //a scan that runs into an inconsistency (eg a pinned hook signature meeting a
        //call site the ast layer can't model) just stops there, like the plain break
        //cases, so the stack count equation below still gets a chance to run
        let frontstack = new StackList();
        //TODO currently unused
        let frontstackconsts = new StackConstants();
        try {
        for (let i = 0; i < section.children.length; i++) {
            let node = section.children[i];
            if (!(node instanceof RawOpcodeNode) || node.unknownstack) { break; }
            if (node.knownStackDiff) {
                frontstack.pop(node.knownStackDiff.in);
                frontstack.push(node.knownStackDiff.out);

                frontstackconsts.popList(node.knownStackDiff.in);
                if (node.knownStackDiff.constout != null) {
                    frontstackconsts.pushOne(node.knownStackDiff.constout);
                } else {
                    frontstackconsts.pushList(node.knownStackDiff.out);
                }
            } else {
                //stop at pinned ops, their signature is already final and scanning past
                //them reaches stack states the organic solver never saw, which its
                //init/trim heuristics then misjudge for the ops that follow
                if (node.opinfo.pinned) { break; }
                let info = node.opinfo.stackinfo;
                if (!info.initializedin) {
                    info.in = frontstack.clone();
                    info.initializedin = true;
                } else {
                    let shortage = frontstack.tryPop(info.in);
                    if (shortage > 0) {
                        if (info.initializedthrough) {
                            if (info.out.tryPopReverse(info.in, info.in.values.length - shortage) != 0) {
                                throw new Error("not compatible");
                            }
                        }
                        info.in.values.splice(0, shortage);
                    }
                    frontstackconsts.popList(info.in);
                }
                if (!info.initializedthrough || !info.initializedout) {
                    break;
                }
                frontstack.push(info.out);
                frontstackconsts.pushList(info.out);
            }
        }
        } catch (e) { }

        //scan through the ops from back to front
        let backstack = new StackList();
        try {
        for (let i = 0; i < section.children.length; i++) {
            let node = section.children[section.children.length - 1 - i];
            if (!(node instanceof RawOpcodeNode) || node.unknownstack) { break; }

            if (node.knownStackDiff) {
                backstack.pop(node.knownStackDiff.out);
                backstack.push(node.knownStackDiff.in);
            } else {
                //stop at pinned ops, same reasoning as the forward scan
                if (node.opinfo.pinned) { break; }
                let info = node.opinfo.stackinfo;
                if (!info.initializedout) {
                    info.out = backstack.clone();
                    info.initializedout = true;
                } else {
                    let shortage = backstack.tryPop(info.out);
                    if (shortage > 0) {
                        if (info.initializedthrough) {
                            if (info.in.tryPopReverse(info.out, info.out.values.length - shortage) != 0) {
                                throw new Error("not compatible");
                            }
                        }
                        info.out.values.splice(0, shortage);
                    }
                }
                if (!info.initializedthrough || !info.initializedin) {
                    break;
                }
                backstack.push(info.in);
            }
        }
        } catch (e) { }

        let unkcount = 0;
        let unktype: OpcodeInfo | null = null;
        let totalstack = 0;
        let hasproblemops = false;
        unknowns.clear();
        for (let child of section.children) {
            if (!(child instanceof RawOpcodeNode) || child.unknownstack) {
                hasproblemops = true;
                break;
            }
            if (child.knownStackDiff) {
                totalstack += child.knownStackDiff.totalChange();
            } else if (child.opinfo.stackinfo.initializedthrough) {
                totalstack += child.opinfo.stackinfo.totalChange();
            } else {
                unktype = child.opinfo;
                unknowns.add(child.opinfo);
                unkcount++;
            }
        }
        if (!hasproblemops && !unktype && totalstack != 0) { throw new Error("total stack doesn't add up to 0"); }
        if (!hasproblemops && unktype && unknowns.size == 1) {
            if (posmod(totalstack, unkcount) != 0) { throw new Error("stack different is not evenly dividable between equal ops"); }
            let diffeach = totalstack / unkcount + unktype.stackinfo.totalChange();
            //might fail if order at front of stack is unknown
            let success = true;
            if (diffeach > 0) {
                success = unktype.stackinfo.out.tryShift(diffeach);
            } else if (diffeach < 0) {
                success = unktype.stackinfo.in.tryShift(-diffeach);
            }
            if (success) {
                unktype.stackinfo.initializedthrough = true;
                unknowns.delete(unktype);
                foundset.add(unktype.id);
            }
        }

        for (let unk of unknowns) {
            let prev = opmap.get(unk.id);
            if (!prev) {
                prev = new Set();
                prev.add(eq);
                opmap.set(unk.id, prev);
            }
            prev.add(eq);
        }
    }

    let opmap = new Map<number, Set<StackDiffEquation>>();
    let pendingEquations: StackDiffEquation[] = [];
    let foundset = new Set<number>();
    //an inconsistent section only invalidates its own equation, don't let it abort
    //the entire callibration (which also prevented the callibration from ever
    //completing and being saved before)
    let failedequations = 0;
    for (let section of allsections) {
        let eq: StackDiffEquation = { section, unknowns: new Set() };
        for (let op of section.children) {
            if (op instanceof RawOpcodeNode) {
                op.opinfo.stackChangeConstraints.add(eq);
            }
        }
        try { testSection(eq); } catch (e) { failedequations++; }
        pendingEquations.push(eq);
    }
    for (let i = 0; i < 3; i++) {
        for (let eq of pendingEquations) {
            try { testSection(eq); } catch (e) { failedequations++; }
        }
        let total = 0;
        let partial = 0;
        let done = 0;
        let missing = new Set<OpcodeInfo>()
        for (let op of calli.mappings.values()) {
            if (op.stackinfo.initializedthrough) { done++; }
            else if (op.stackinfo.initializedin || op.stackinfo.initializedout) { partial++; }
            else { missing.add(op); }
            total++;
        }
        console.log("total", total, "done", done, "partial", partial, "incomplete", missing.size, "eqfailed", failedequations);
    }
    calli.foundParameters = true;
}

export function getArgType(script: clientscriptdata | clientscript) {
    let res = new StackDiff();
    res.int = script.intargcount;
    res.long = script.longargcount;
    res.string = script.stringargcount;
    return res;
}

export function getReturnType(calli: ClientscriptObfuscation, ops: ClientScriptOp[], endindex = ops.length) {
    let res = new StackList();
    //the jagex compiler appends a default return with null constants to the script, even if this would be dead code
    //endindex-1=return, pushconsts begins at -2
    for (let i = endindex - 2; i >= 0; i--) {
        let op = ops[i];
        let opinfo = calli.getNamedOp(op.opcode);
        if (opinfo.id == namedClientScriptOps.pushconst) {
            if (op.imm == 0) { res.int(); }
            if (op.imm == 1) { res.long(); }
            if (op.imm == 2) { res.string(); }
        } else if (opinfo.id == namedClientScriptOps.pushint) {
            res.int();
        } else if (opinfo.id == namedClientScriptOps.pushlong) {
            res.long();
        } else if (opinfo.id == namedClientScriptOps.pushstring) {
            res.string();
        } else {
            break;
        }
    }
    res.values.reverse();
    return res;
}

//TODO remove/hide
globalThis.getop = (opid: string) => {
    let id = -1;
    //don't use match because it breaks console hints
    if (opid.startsWith("unk")) {
        id = +opid.slice(3);
    } else {
        for (let op in knownClientScriptOpNames) {
            if (knownClientScriptOpNames[op] == opid) {
                id = +op;
            }
        }
    }
    let calli: ClientscriptObfuscation = globalThis.deob;
    return calli.decodedMappings.get(id);
};

function firstKey<T>(map: Map<T, any>) {
    return map.keys().next().value as T;
}
