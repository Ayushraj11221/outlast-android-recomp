import java.util.Map;
import ghidra.app.script.GhidraScript;

public class FastAnalysis extends GhidraScript {
    @Override
    public void run() throws Exception {
        Map<String, String> opts = getCurrentAnalysisOptionsAndValues(currentProgram);
        String[] disableKeywords = new String[] {
            "Address Table",
            "Demangler",
            "Decompiler",
            "Aggressive Instruction",
            "PDB",
            "DWARF",
            "RTTI",
            "Scalar Operand",
            "Stack",
            "Propagate External"
        };

        for (String key : opts.keySet()) {
            String lower = key.toLowerCase();
            for (String kw : disableKeywords) {
                if (lower.contains(kw.toLowerCase())) {
                    if ("true".equalsIgnoreCase(opts.get(key))) {
                        setAnalysisOption(currentProgram, key, "false");
                        println("[FastAnalysis] Disabled: " + key);
                    }
                    break;
                }
            }
        }
    }
}
