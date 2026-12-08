# Pre-script: disable OOM-prone and noisy analyzers using GhidraScript's native API
opts = getCurrentAnalysisOptionsAndValues(currentProgram)
disable_keywords = [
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
]

for key in opts.keySet():
    if any(kw.lower() in key.lower() for kw in disable_keywords):
        if opts.get(key) == "true":
            setAnalysisOption(currentProgram, key, "false")
            print("[fast_analysis] Disabled: " + key)
