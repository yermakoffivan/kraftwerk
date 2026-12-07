#!/usr/bin/env python3
"""Applies a type to a stack variable at the local_N a pseudo C listing
gives for it (lit has no command substitution).

apply-local.py LISTING DECLARED SERVER BINARY FUNC DECL VAR [server flags...]
DECLARED is the declaration the listing shows ("int n").
"""
import re
import subprocess
import sys

listing, declared, server, binary, func, decl, var = sys.argv[1:8]
text = open(listing).read()
m = re.search(re.escape(declared) + r';.*\(local_([0-9a-fA-F]+)\)', text)
if not m:
    sys.exit("no '%s' with a local_N in %s" % (declared, listing))
args = '{"target":"local:%s:-%s","decl":"%s","var":"%s"}' % (func, m.group(1), decl, var)
sys.exit(subprocess.run([server, binary, *sys.argv[8:], '--tool=apply_type', '--tool-args=' + args]).returncode)
