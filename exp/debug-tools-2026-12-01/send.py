#!/usr/bin/env python3
# send.py <outdir> <item> [<item>...]   items joined with ';' and appended as one line to <outdir>/input.txt
# special items: TERM (shift-cmd-T), CMD:<text> (type text then Enter), ENTER, ESC, TAB
import sys, os
out = sys.argv[1]
items = []
BS = chr(92)
for it in sys.argv[2:]:
    if it == "TERM":
        items += ["d e05b", "d 2a", "d 14", "u 14", "u 2a", "u e05b"]
    elif it.startswith("CMD:"):
        items.append("t" + it[4:] + BS + "n")
    elif it == "ENTER":
        items.append("t" + BS + "n")
    elif it == "ESC":
        items += ["d 01", "u 01"]
    elif it == "TAB":
        items += ["d 0f", "u 0f"]
    else:
        items.append(it)
for it in items:
    assert ";" not in it, "no ; inside items: " + it
with open(os.path.join(out, "input.txt"), "a", newline="\n") as f:
    f.write(";".join(items) + "\n")
print(";".join(items))
