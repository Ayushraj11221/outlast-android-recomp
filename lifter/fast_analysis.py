# Pre-script: disable heavy analyzers that cause Java heap OOM on large UE3 binaries
opts = currentProgram.getOptions("Analyzers")
for name in [
    "Decompiler Parameter ID",
    "Decompiler Switch Analysis",
    "Address Table Analyzer",
    "Aggressive Instruction Finder"
]:
    if opts.contains(name):
        opts.setBoolean(name, False)
