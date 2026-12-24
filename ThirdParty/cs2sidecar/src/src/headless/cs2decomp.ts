// Decompile CS2 clientscripts (idx12) to readable TS. Usage: node dist/cs2decomp.js <id,id,...> [--opnames <exe_opnames.json>] [--raw]
// --raw also writes cs2_<id>.ops.txt, the decoded ops one per line.
import { EngineCache } from "3d/modeltothree";
import { setExeOpNames, setExeOpLabels, setExeOpWidths } from "clientscript/callibrator";
import { GameCacheLoader } from "cache/sqlite";
import { renderClientScript, prepareClientScript } from "clientscript/index";
import { getOpName } from "clientscript/definitions";
import { parse } from "opdecoder";
import * as fs from "fs";

const CLIENTSCRIPT_MAJOR = 12;

const CACHE = "C:\\ProgramData\\Jagex\\RuneScape";

(async () => {
    const ni = process.argv.indexOf("--opnames", 3);
    if (ni > 0 && process.argv[ni + 1]) {
        const rows = JSON.parse(fs.readFileSync(process.argv[ni + 1], "utf8"));
        setExeOpNames(rows.filter((q: any) => q && typeof q.op == "number" && typeof q.name == "string" && /^[A-Z][A-Z0-9_]*$/.test(q.name)));
        setExeOpLabels(rows.filter((q: any) => q && typeof q.op == "number" && typeof q.label == "string"));
        setExeOpWidths(rows.filter((q: any) => q && typeof q.op == "number" && typeof q.width == "number"));
    }
    let engine = await EngineCache.create(new GameCacheLoader(CACHE, false));
    let source = engine.rawsource;
    for (let id of process.argv[2].split(",").map(Number)) {
        let buf = await source.getFileById(CLIENTSCRIPT_MAJOR, id).catch(() => null);
        if (!buf) { console.log("// script " + id + " NO FILE"); continue; }
        let text: string;
        try {
            text = await renderClientScript(source, buf as Buffer, id);
        } catch (e) {
            // the first renderClientScript call in a fresh process always throws
            // "not compatible" (lazy init inside rsmv); retry once now that it's warm
            try {
                text = await renderClientScript(source, buf as Buffer, id);
            } catch (e2) {
                console.log("// script " + id + " DECOMPILE ERROR: " + (e2 as Error).message);
                console.log((e2 as Error).stack);
                continue;
            }
        }
        fs.writeFileSync("cs2_" + id + ".txt", text);
        if (process.argv.includes("--raw")) {
            await prepareClientScript(source);
            let script = parse.clientscript.read(buf as Buffer, source);
            fs.writeFileSync("cs2_" + id + ".ops.txt", script.opcodedata.map((op, i) => `${i}\t${getOpName(op.opcode)}\t${op.imm}${op.imm_obj != null ? "\t" + JSON.stringify(op.imm_obj) : ""}`).join("\n") + "\n");
        }
        console.log("// ===== script " + id + " (" + text.length + " chars) -> cs2_" + id + ".txt =====");
    }
    process.exit(0);
})().catch(e => { console.error("ERR", e); process.exit(1); });
