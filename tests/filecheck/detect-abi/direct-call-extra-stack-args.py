#
# This file is distributed under the MIT License. See LICENSE.md for details.
#

"""Attach a per-callsite prototype copied from the callee to caller's direct call.

direct-call-extra-stack-args.py MODEL.yml CALLER_ADDR CALLEE_ADDR"""

import copy
import sys

import yaml

path, caller_addr, callee_addr = sys.argv[1], int(sys.argv[2], 16), int(sys.argv[3], 16)
with open(path) as f:
    model = yaml.safe_load(f)

caller_entry = f"0x{caller_addr:x}:Code_x86_64"
callee_entry = f"0x{callee_addr:x}:Code_x86_64"
functions = model["Functions"]
caller = next(fn for fn in functions if fn["Entry"] == caller_entry)
callee = next(fn for fn in functions if fn["Entry"] == callee_entry)

callee_def_path = callee["Prototype"]["Definition"]
callee_id = int(callee_def_path.rsplit("/", 1)[1].split("-", 1)[0])
typedefs = model["TypeDefinitions"]
callee_td = next(td for td in typedefs if td["ID"] == callee_id and td["Kind"] == "RawFunctionDefinition")

new_id = max(td["ID"] for td in typedefs) + 1
new_td = copy.deepcopy(callee_td)
new_td["ID"] = new_id
typedefs.append(new_td)

caller.setdefault("CallSitePrototypes", []).append({
    "CallerBlockAddress": caller_entry,
    "Prototype": {
        "Kind": "DefinedType",
        "Definition": f"/TypeDefinitions/{new_id}-RawFunctionDefinition",
    },
})

with open(path, "w") as f:
    yaml.safe_dump(model, f, sort_keys=False)
