"""Whether the compiler refuses what src/main.pion says it has to: python3 run.py <pionc> <dir>, from anywhere.

The program has to compile as it stands. In a copy of it in <dir>, with the lines behind `//! ` put in, each of these has to
be refused, and with the error named there. No other line may be, or the case would fail for a reason that is not its own."""
import json
import os
import re
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
WRONG = re.compile(r'( *)//! (E_[A-Z_]+) (?=\S)')


def check(pionc, package):
    p = subprocess.run([pionc, 'check', '--json', package], stdout=subprocess.PIPE, universal_newlines=True)
    told = json.loads(p.stdout)
    if told['ok'] != (p.returncode == 0):
        sys.exit(f'{package}: exit {p.returncode}, but {p.stdout}')
    return told['ok'], [(d['file'], d['line'], d['code'], d['message']) for d in told['diagnostics']]


def main():
    pionc, copy = sys.argv[1], os.path.join(os.path.abspath(sys.argv[2]), 'aio-refused')
    ok, told = check(pionc, HERE)
    if not ok or told:
        sys.exit(f'without the wrong lines: {told}')

    with open(os.path.join(HERE, 'src', 'main.pion')) as f:
        lines = f.read().split('\n')
    want = {}
    for i, line in enumerate(lines):
        m = WRONG.match(line)
        if m:
            want[i + 1] = m.group(2)
            lines[i] = m.group(1) + line[m.end():]
    os.makedirs(os.path.join(copy, 'src'), exist_ok=True)
    source = os.path.join(copy, 'src', 'main.pion')
    with open(source, 'w') as f:
        f.write('\n'.join(lines))
    with open(os.path.join(HERE, 'pion.toml')) as f:
        settings = f.read()
    with open(os.path.join(copy, 'pion.toml'), 'w') as f:
        f.write(settings.replace('"../.."', json.dumps(os.path.dirname(os.path.dirname(HERE)))))

    _, told = check(pionc, copy)
    bad = [f'line {line}: {code}, {message}' for file, line, code, message in told
           if os.path.realpath(file) != os.path.realpath(source) or line not in want]
    for line, code in want.items():
        if code not in [c for _, at, c, _ in told if at == line]:
            bad.append(f'line {line} has to be refused with {code}: {lines[line - 1].strip()}')
    if bad or not want:
        sys.exit('\n'.join(bad) or 'no wrong lines')
    print(f'{len(want)} wrong uses, each refused')


main()
