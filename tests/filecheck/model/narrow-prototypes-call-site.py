#
# This file is distributed under the MIT License. See LICENSE.md for details.
#
# narrow-prototypes-call-site.py MODEL: give the only call through a pointer in
# MODEL the prototype of the function `low`, as functions and calls with equal
# prototypes share one.

import re
import sys

path = sys.argv[1]
with open(path) as stream:
    text = stream.read()

reference = r'Definition: "/TypeDefinitions/\d+-CABIFunctionDefinition"'
functions = re.split(r"(?m)^(?=  - Entry: )", text)
low = next(f for f in functions if re.search(r"(?m)^    Name: low$", f))
shared = re.search(r"(?m)^    Prototype:\n      Kind: DefinedType\n      (" + reference + ")", low)[1]

sites = re.compile(r'(CallerBlockAddress: .*\n +Prototype:\n +Kind: DefinedType\n +)Definition: ".*"')
text, count = sites.subn(lambda match: match[1] + shared, text)
assert count == 1

with open(path, "w") as stream:
    stream.write(text)
