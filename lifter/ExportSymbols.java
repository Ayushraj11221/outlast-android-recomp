import java.io.BufferedWriter;
import java.io.File;
import java.io.FileWriter;
import java.util.ArrayList;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Map;
import ghidra.app.script.GhidraScript;
import ghidra.program.model.listing.Function;
import ghidra.program.model.listing.FunctionIterator;
import ghidra.program.model.symbol.Reference;
import ghidra.program.model.symbol.ReferenceIterator;
import ghidra.program.model.symbol.Symbol;
import ghidra.program.model.symbol.SymbolIterator;
import ghidra.program.model.symbol.SymbolTable;

public class ExportSymbols extends GhidraScript {
    private static String esc(String s) {
        if (s == null) return "";
        return s.replace("\\", "\\\\").replace("\"", "\\\"").replace("\n", "\\n").replace("\r", "");
    }

    @Override
    public void run() throws Exception {
        String[] args = getScriptArgs();
        String outPath = (args.length > 0) ? args[0] : "build/olgame_symbols.json";
        File outFile = new File(outPath);
        if (outFile.getParentFile() != null) {
            outFile.getParentFile().mkdirs();
        }

        List<String> funcEntries = new ArrayList<String>();
        FunctionIterator funcs = currentProgram.getFunctionManager().getFunctions(true);
        while (funcs.hasNext() && !monitor.isCancelled()) {
            Function f = funcs.next();
            long entry = f.getEntryPoint().getOffset();
            long size = f.getBody().getNumAddresses();
            funcEntries.add("{\"name\":\"" + esc(f.getName()) + "\",\"address\":\"0x" + Long.toHexString(entry) + "\",\"size\":" + size + "}");
        }

        Map<String, List<String>> importsMap = new LinkedHashMap<String, List<String>>();
        List<String> jumpTables = new ArrayList<String>();
        SymbolTable symTable = currentProgram.getSymbolTable();
        SymbolIterator extSyms = symTable.getExternalSymbols();
        while (extSyms.hasNext() && !monitor.isCancelled()) {
            Symbol s = extSyms.next();
            String lib = (s.getParentNamespace() != null) ? s.getParentNamespace().getName() : "UNKNOWN";
            if (!importsMap.containsKey(lib)) {
                importsMap.put(lib, new ArrayList<String>());
            }
            importsMap.get(lib).add("\"" + esc(s.getName()) + "\"");
        }

        SymbolIterator allSyms = symTable.getAllSymbols(true);
        while (allSyms.hasNext() && !monitor.isCancelled()) {
            Symbol s = allSyms.next();
            if (s.getName().startsWith("switchD_") || s.getName().startsWith("caseD_")) {
                jumpTables.add("\"0x" + Long.toHexString(s.getAddress().getOffset()) + "\"");
            }
        }

        BufferedWriter w = new BufferedWriter(new FileWriter(outFile));
        w.write("{\n");
        w.write("  \"image_base\": \"0x" + Long.toHexString(currentProgram.getImageBase().getOffset()) + "\",\n");
        w.write("  \"functions\": [\n    " + String.join(",\n    ", funcEntries) + "\n  ],\n");
        w.write("  \"jump_tables\": [" + String.join(", ", jumpTables) + "],\n");
        w.write("  \"imports\": {\n");
        int idx = 0;
        for (Map.Entry<String, List<String>> e : importsMap.entrySet()) {
            w.write("    \"" + esc(e.getKey()) + "\": [" + String.join(", ", e.getValue()) + "]");
            idx++;
            if (idx < importsMap.size()) w.write(",");
            w.write("\n");
        }
        w.write("  }\n");
        w.write("}\n");
        w.close();
        println("[ExportSymbols] Wrote " + funcEntries.size() + " functions and " + importsMap.size() + " DLLs to " + outPath);
    }
}
