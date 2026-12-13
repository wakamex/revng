#
# This file is distributed under the MIT License. See LICENSE.md for details.
#

"""Declare the function at an address NoReturn in a model, adding the function when the model has none there.

model-noreturn.py MODEL.yml ADDRESS"""

import sys

import yaml

path, address = sys.argv[1], int(sys.argv[2], 16)
with open(path) as f:
    model = yaml.safe_load(f)
entry = f"0x{address:x}:Code_x86_64"
functions = model.setdefault("Functions", [])
function = next((f for f in functions if f["Entry"] == entry), None)
if function is None:
    function = {"Entry": entry}
    functions.append(function)
    functions.sort(key=lambda f: int(f["Entry"].split(":")[0], 16))
attributes = function.setdefault("Attributes", [])
if "NoReturn" not in attributes:
    attributes.append("NoReturn")
with open(path, "w") as f:
    yaml.safe_dump(model, f, sort_keys=False)
