# Headless Ghidra script (Jython 2.7) to export OLGame.exe symbols to JSON.
# @category Analysis

import json
import os


def hex_addr(addr):
    if addr is None:
        return None
    return "0x%x" % addr.getOffset()


def export_symbols(out_path):
    fm = currentProgram.getFunctionManager()
    listing = currentProgram.getListing()
    ext_mgr = currentProgram.getExternalManager()

    functions = []
    for func in fm.getFunctions(True):
        functions.append({
            "name": func.getName(),
            "address": hex_addr(func.getEntryPoint()),
            "size": int(func.getBody().getNumAddresses()),
            "calling_convention": func.getCallingConventionName(),
            "is_thunk": bool(func.isThunk()),
            "is_external": bool(func.isExternal()),
        })

    jump_tables = []
    for instr in listing.getInstructions(True):
        flow = instr.getFlowType()
        if flow.isJump() and flow.isComputed():
            targets = [
                hex_addr(ref.getToAddress())
                for ref in instr.getReferencesFrom()
                if ref.getReferenceType().isJump()
            ]
            containing = fm.getFunctionContaining(instr.getAddress())
            jump_tables.append({
                "address": hex_addr(instr.getAddress()),
                "function": containing.getName() if containing is not None else None,
                "targets": targets,
            })

    imports = {}
    total_imports = 0
    for lib_name in ext_mgr.getExternalLibraryNames():
        entries = []
        loc_iter = ext_mgr.getExternalLocations(lib_name)
        while loc_iter.hasNext():
            loc = loc_iter.next()
            entries.append({
                "name": loc.getLabel(),
                "original_name": loc.getOriginalImportedName(),
                "address": hex_addr(loc.getAddress()),
            })
        if entries:
            imports[lib_name] = entries
            total_imports += len(entries)

    payload = {
        "program": {
            "name": currentProgram.getName(),
            "image_base": hex_addr(currentProgram.getImageBase()),
            "language": str(currentProgram.getLanguageID()),
            "compiler": str(currentProgram.getCompilerSpec().getCompilerSpecID()),
        },
        "summary": {
            "function_count": len(functions),
            "jump_table_count": len(jump_tables),
            "external_dll_count": len(imports),
            "external_import_count": total_imports,
        },
        "functions": functions,
        "jump_tables": jump_tables,
        "imports": imports,
    }

    out_dir = os.path.dirname(os.path.abspath(out_path))
    if out_dir and not os.path.exists(out_dir):
        os.makedirs(out_dir)

    with open(out_path, "w") as f:
        json.dump(payload, f, indent=2)

    print("Exported %d functions, %d jump tables, %d imports (%d DLLs) -> %s" % (
        len(functions), len(jump_tables), total_imports, len(imports), out_path
    ))


args = getScriptArgs()
output_path = args[0] if len(args) > 0 else os.path.join("build", "olgame_symbols.json")
export_symbols(output_path)
