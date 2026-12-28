"""What a program may notice of a package's next version: a file for each change, until a release makes rows of them.

packages/<package>/changes/<name>.md holds one row of the table "Changed behaviour" in the READMEs of the package, without
its version: in English on the first line and, where there is a README.zh.md, in Chinese on the second, links as the
READMEs have them. So two changes never write at the same place, and none has to guess the version that it comes out with.

Elsewhere a README marks what is in no version yet by the last one that is out: `(after 0.1.0)`, or `0.1.0 之后` in Chinese.

    python3 scripts/changes.py <package>          for a release, once its pion.toml has the new version: puts the rows into
                                                  the READMEs, deletes the files, and makes that version of each such mark
    python3 scripts/changes.py --check [<base>]   for a pull request, against the commit that it goes on top of
"""
import re
import subprocess
import sys
from itertools import takewhile
from pathlib import Path

HEADS = {
    "README.md": "| Version | Before | Now | What to change |",
    "README.zh.md": "| 版本 | 以前 | 现在 | 要改什么 |",
}
# Never what is said of something else, as "a `pionc` after 0.1.0" or "0.1.0 之后的 `pionc`".
MARKS = {
    "README.md": [(r"(?:(?<=\()|(?<=,\s))after(\s)(\d+\.\d+\.\d+)\b", r"since\g<1>{}")],
    "README.zh.md": [(r"()(\d+\.\d+\.\d+) 之后的版本", "{} 及以后的版本"), (r"()(\d+\.\d+\.\d+) 之后(?!的)", "{} 起")],
}
SHAPE = ("`| Before | Now | What to change |` in English and, where there is a README.zh.md, the same in Chinese on the next "
         "line, without the version, which the release fills in")


def shown(commit, path):
    """A file as it is in a commit, empty where it is not."""
    done = subprocess.run(["git", "show", f"{commit}:{path.as_posix()}"], capture_output=True)
    return done.stdout.decode() if done.returncode == 0 else ""


def version(toml):
    found = re.search(r'^version = "(.+?)"', toml, re.M)
    return found[1] if found else None


def number(version):
    return [int(part) for part in version.split(".")]


def numbered(page, text, new):
    """The text with this version in place of each mark by an older one."""
    for mark, says in MARKS[page.name]:
        text = re.sub(mark, lambda found: found.expand(says.format(new)) if number(found[2]) < number(new) else found[0], text)
    return text


def table(text, head):
    """The index of the line where the rows begin, or None, and how many there are."""
    lines = text.split("\n")
    if head not in lines:
        return None, 0
    start = lines.index(head) + 2
    return start, len(list(takewhile(lambda line: line.startswith("|"), lines[start:])))


def readmes(package):
    """Each with the head of its table. A file of `changes` has a line for each, in this order."""
    return {package / name: head for name, head in HEADS.items() if (package / name).exists()}


def files(package):
    return sorted((package / "changes").glob("*"))


def wrong_files(package):
    for path in files(package):
        lines = path.read_text(encoding="utf-8").splitlines() if path.is_file() else []
        rows = [[cell.strip() for cell in re.split(r"(?<!\\)\|", line)] for line in lines]
        names = [[sorted(cell.split("`")[1::2]) for cell in row] for row in rows]
        a_row = [False, True, True, True, False]
        if path.suffix != ".md" or [[bool(cell) for cell in row] for row in rows] != [a_row] * len(readmes(package)):
            yield f"file={path}::A change is a file <name>.md with {SHAPE}"
        elif len(lines) == 2 and not re.search("[\u4e00-\u9fff]", lines[1]):
            yield f"file={path},line=2::The second line has to be in Chinese"
        elif names[0] != names[-1]:  # packages/aio/e2e/docs asks the same of the tables
            yield f"file={path}::The names in backquotes have to be the same in both lines, cell by cell"


def check(base):
    subprocess.run(["git", "cat-file", "-e", f"{base}^{{commit}}"], check=True)
    for toml in sorted(Path("packages").glob("*/pion.toml")):
        package = toml.parent
        yield from wrong_files(package)
        new = version(toml.read_text(encoding="utf-8"))
        for page in readmes(package):
            text = page.read_text(encoding="utf-8")
            for line, (is_there, should) in enumerate(zip(text.split("\n"), numbered(page, text, new).split("\n")), 1):
                if is_there != should:
                    yield (f"file={page},line={line}::This marks something as in no version yet, but by one before {new}. A release "
                           f"runs `python3 scripts/changes.py {package.name}`, any other change marks it by {new}")
        if new != version(shown(base, toml)):
            if files(package):
                yield f"file={toml}::{new} leaves files in {package}/changes: run `python3 scripts/changes.py {package.name}`"
            continue
        for page, head in readmes(package).items():
            start, count = table(page.read_text(encoding="utf-8"), head)
            if count > table(shown(base, page), head)[1]:
                yield (f"file={page},line={start + 1}::Only a release adds rows here, or changes made at the same time conflict. "
                       f"Take yours out of the READMEs and put it into a file, {package}/changes/<name>.md, with {SHAPE}")


def release(package):
    """Changes nothing when something is wrong, and returns what."""
    toml = package / "pion.toml"
    new = version(toml.read_text(encoding="utf-8"))
    before = {page: page.read_text(encoding="utf-8") for page in readmes(package)}
    texts = {page: numbered(page, text, new) for page, text in before.items()}
    if not files(package) and texts == before:
        print(f"{package}: no changes")
        return []
    wrong = list(wrong_files(package))
    if new == version(shown("origin/main", toml)):
        wrong.append(f"file={toml}::{new} is out already: raise the version first")
    wrong += [f"file={page}::It has no table yet: put `{head}` and `| --- | --- | --- | --- |` where it belongs"
              for page, head in readmes(package).items() if files(package) and table(texts[page], head)[0] is None]
    if wrong:
        return wrong
    rows = [path.read_text(encoding="utf-8").splitlines() for path in files(package)]
    for language, (page, head) in enumerate(readmes(package).items()):
        lines = texts[page].split("\n")
        start = table(texts[page], head)[0] or 0
        lines[start:start] = [f"| {new} {row[language].strip()}" for row in rows]
        page.write_text("\n".join(lines), encoding="utf-8")
    for path in files(package):
        path.unlink()
    print(f"{package}: {len(rows)} rows for {new}")
    return []


def main(args):
    if args[:1] == ["--check"] and len(args) <= 2:
        merge_base = ["git", "merge-base", "HEAD", "origin/main"]
        wrong = list(check(args[1] if len(args) == 2 else subprocess.check_output(merge_base, text=True).strip()))
    elif len(args) == 1 and (Path("packages") / args[0] / "pion.toml").exists():
        wrong = release(Path("packages") / args[0])
    else:
        sys.exit(__doc__)
    for line in wrong:
        print(f"::error {line}")
    sys.exit(1 if wrong else 0)


if __name__ == "__main__":
    main(sys.argv[1:])
