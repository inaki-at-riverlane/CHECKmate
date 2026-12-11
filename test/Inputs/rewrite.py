"""Rewrites files in place, for tests that need content split-file cannot
produce.

Usage: rewrite.py crlf FILE...             LF -> CRLF
       rewrite.py no-final FILE...         drop the final newline
       rewrite.py replace OLD NEW FILE...  replace OLD with NEW, e.g. to spell
                                           'RUN:' without lit running it
"""
import sys

mode, args = sys.argv[1], sys.argv[2:]
if mode == "replace":
    old, new, args = args[0].encode(), args[1].encode(), args[2:]
for path in args:
    with open(path, "rb") as f:
        data = f.read()
    if mode == "crlf":
        data = data.replace(b"\r\n", b"\n").replace(b"\n", b"\r\n")
    elif mode == "no-final":
        data = data[:-2] if data.endswith(b"\r\n") else data.rstrip(b"\n")
    elif mode == "replace":
        data = data.replace(old, new)
    else:
        sys.exit("unknown mode: " + mode)
    with open(path, "wb") as f:
        f.write(data)
