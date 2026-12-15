"""Lists the calls whose return address the generated code cannot resume at.

After a call (JAL/JALR/BAL...) the generated function sets the return address and, when the callee returned,
continues at it. When the analyzer split a function right after a call, the return address lies in the next
generated function; unless that address is a function start or one of the next function's resume labels
("case 0x...: goto label_..."), the dispatcher finds no code there and the game thread stops
("[guest-branch:missing-target] ... op=EE scheduler"). Each address printed here can be fixed by an entry point in
the game's recompiler configuration (inside a decoded function an entry point becomes a resume label).

    python tools/return_targets.py [<runner folder>]    (default: ps2xRuntime/src/runner)
"""
import bisect
import os
import re
import sys

RANGE = re.compile(r'^// Address: 0x([0-9a-fA-F]+) - 0x([0-9a-fA-F]+)', re.M)
LABEL = re.compile(r'case 0x([0-9a-fA-F]+)u: goto label_')
RETURN = re.compile(r'SET_GPR_U32\(ctx, 31, 0x([0-9a-fA-F]+)u\)')


def analyze(folder):
    """(functions, problems): problems are (return address, the calling function, the function that holds it)."""
    functions = []  # (start, end, labels, returns)
    for name in os.listdir(folder):
        if not name.startswith('sub_') or not name.endswith('.cpp'):
            continue
        text = open(os.path.join(folder, name), encoding='utf-8', errors='replace').read()
        found = RANGE.search(text)
        if not found:
            continue
        start, end = int(found.group(1), 16), int(found.group(2), 16)
        labels = {int(x, 16) for x in LABEL.findall(text)}
        returns = {int(x, 16) for x in RETURN.findall(text)}
        functions.append((start, end, labels, returns))
    functions.sort()
    starts = [f[0] for f in functions]
    problems = []
    for start, end, _, returns in functions:
        for ret in sorted(returns):
            if start <= ret < end:
                continue  # resumes inside its own function
            index = bisect.bisect_right(starts, ret) - 1
            if index >= 0 and starts[index] == ret:
                continue  # a function starts there
            if index >= 0 and functions[index][0] <= ret < functions[index][1] and ret in functions[index][2]:
                continue  # a resume label of the function that holds it
            holder = '0x%X' % functions[index][0] if index >= 0 and ret < functions[index][1] else 'none'
            problems.append((ret, start, holder))
    return functions, problems


def main():
    folder = sys.argv[1] if len(sys.argv) > 1 else os.path.join(
        os.path.dirname(os.path.dirname(os.path.abspath(__file__))), 'ps2xRuntime', 'src', 'runner')
    functions, problems = analyze(folder)
    for ret, caller, holder in problems:
        print('return 0x%08X  (call in sub_%08X; held by %s)' % (ret, caller, holder))
    print('%d function(s), %d unresumable return address(es)' % (len(functions), len(problems)))


if __name__ == '__main__':
    main()
