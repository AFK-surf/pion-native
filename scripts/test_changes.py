"""scripts/changes.py on a small repository of its own, as pull requests and releases use it."""
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

from changes import HEADS

SCRIPT = str(Path(__file__).with_name("changes.py"))
A, B = "packages/a/changes/a.md", "packages/a/changes/b.md"
ENGLISH = "| It was so | There is `f`, see [more](#f) | Nothing |"
CHINESE = "| 以前这样 | 有了 `f`，见[详情](#f) | 不用改 |"
GOOD = f"{ENGLISH}\n{CHINESE}\n"


def toml(version):
    return f'[package]\nname = "a"\nversion = "{version}"\n\n[dependencies]\nb = {{ version = "9.9.9" }}\n'


def page(head, *rows):
    return "\n".join(["# A", "", head, "| --- | --- | --- | --- |", *rows, "", "| Another | table |", "| --- | --- |", ""])


def pages(*rows):
    return {f"packages/a/{name}": page(head, *rows) for name, head in HEADS.items()}


class Changes(unittest.TestCase):
    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.root = Path(folder.name)
        self.write({"packages/a/pion.toml": toml("0.1.0"), **pages("| 0.1.0 | a | b | c |"),
                    "packages/plain/pion.toml": toml("0.1.0"), "packages/plain/README.md": "# Plain\n"})
        self.git("init", "-q")
        self.git("add", "-A")
        self.git("-c", "user.name=t", "-c", "user.email=t@example.com", "commit", "-q", "-m", "first")
        self.git("update-ref", "refs/remotes/origin/main", "HEAD")

    def git(self, *args):
        subprocess.run(["git", "-C", str(self.root), *args], check=True)

    def write(self, texts):
        for name, text in texts.items():
            path = self.root / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text(text, encoding="utf-8")

    def all(self):
        return {str(path.relative_to(self.root)): path.read_text(encoding="utf-8")
                for path in (self.root / "packages").rglob("*") if path.is_file()}

    def expect(self, args, *errors):
        """Every error matches the expression at its place, and without any the script succeeds."""
        done = subprocess.run([sys.executable, "-B", SCRIPT, *args], cwd=self.root, capture_output=True, encoding="utf-8")
        said = [line for line in done.stdout.splitlines() if line.startswith("::error ")]
        self.assertEqual((done.returncode, len(said)), (1 if errors else 0, len(errors)), done.stdout + done.stderr)
        for line, error in zip(said, errors):
            self.assertRegex(line, error)

    def test_a_change_is_a_file(self):
        self.write({A: GOOD, B: GOOD, "packages/plain/changes/a.md": ENGLISH})
        self.expect(["--check"])
        self.expect(["--check", "HEAD"])

    def test_only_a_release_adds_rows(self):
        self.write(pages("| 0.2.0 | x | y | z |", "| 0.1.0 | a | b | c |"))
        self.expect(["--check"], *[f"file=packages/a/{name},line=5::Only a release .*/changes/<name>.md" for name in HEADS])
        self.write({"packages/a/pion.toml": toml("0.2.0")})
        self.expect(["--check"])

    def test_what_rows_say_may_change(self):
        self.write(pages("| 0.1.0 | a | better | c |"))
        self.expect(["--check"])

    def test_files_that_make_no_row(self):
        for text, error in (
            (f"{ENGLISH}\n", "in Chinese on the next line"),
            (f"{ENGLISH}\n\n{CHINESE}\n", "on the next line"),
            (f"| 0.2.0 {ENGLISH}\n| 0.2.0 {CHINESE}\n", "without the version"),
            (GOOD.replace("Nothing", ""), "Before . Now . What"),
            (GOOD.replace("`f`", "`f`|g"), "Before . Now . What"),
            (f"{ENGLISH}\n{ENGLISH}\n", "line=2::.* Chinese"),
            (GOOD.replace("有了 `f`", "有了 f"), "backquotes"),
        ):
            with self.subTest(text):
                self.write({A: text})
                self.expect(["--check"], f"file={A}.*{error}")
        self.write({A: GOOD, "packages/a/changes/b": GOOD, "packages/a/changes/c.md/d.md": GOOD})
        self.expect(["--check"], *[f"file=packages/a/changes/{name}::.*<name>.md" for name in ("b", "c.md")])

    def test_a_release_makes_rows_of_the_files(self):
        self.write({A: GOOD.replace("\n", "  \n"), B: GOOD.replace("It", "That")})
        before = self.all()
        self.expect(["a"], "file=packages/a/pion.toml::0.1.0 is out already")
        self.assertEqual(self.all(), before)

        self.write({"packages/a/pion.toml": toml("0.2.0")})
        self.expect(["--check"], "file=packages/a/pion.toml::0.2.0 leaves files .*`python3 scripts/changes.py a`")
        self.expect(["a"])
        self.expect(["--check"])
        after = {name: text for name, text in before.items() if name not in (A, B)}
        after["packages/a/pion.toml"] = toml("0.2.0")
        for name, second in ("README.md", ENGLISH.replace("It", "That")), ("README.zh.md", CHINESE):
            first = ENGLISH if name == "README.md" else CHINESE
            after[f"packages/a/{name}"] = page(HEADS[name], f"| 0.2.0 {first}", f"| 0.2.0 {second}", "| 0.1.0 | a | b | c |")
        self.assertEqual(self.all(), after)

        # Another change came into main meanwhile.
        self.write({A: GOOD})
        self.expect(["a"])
        self.assertEqual(self.all()["packages/a/README.zh.md"].count("| 0.2.0 |"), 3)

    def test_a_release_says_since_when(self):
        marked = {
            "packages/a/README.md": "`f` (after 0.1.0; before,\nnone) takes a `c` after 0.1.0, after\n0.1.0, and 0.1.0 after all.\n",
            "packages/a/README.zh.md": "`f`（0.1.0 之后；以前没有）要 0.1.0 之后的 `c`。\n\n要 0.1.0 之后的版本。\n",
        }
        self.write(marked)
        before = self.all()
        self.expect(["--check"])
        self.expect(["a"])
        self.assertEqual(self.all(), before)

        self.write({"packages/a/pion.toml": toml("0.2.0")})
        wrong = "::This marks something .* before 0.2.0. .*`python3 scripts/changes.py a`"
        self.expect(["--check"], *[f"file=packages/a/README{line}{wrong}" for line in
                                   (".md,line=1", ".md,line=2", ".md,line=3", ".zh.md,line=1", ".zh.md,line=3")])
        self.expect(["a"])
        self.expect(["--check"])
        after = self.all()
        self.assertEqual(after["packages/a/README.md"],
                         "`f` (since 0.2.0; before,\nnone) takes a `c` after 0.1.0, since\n0.2.0, and 0.1.0 after all.\n")
        self.assertEqual(after["packages/a/README.zh.md"], "`f`（0.2.0 起；以前没有）要 0.1.0 之后的 `c`。\n\n要 0.2.0 及以后的版本。\n")

        # Once it is out, what is new again is marked by it, and one that was made before that fails.
        self.git("add", "-A")
        self.git("-c", "user.name=t", "-c", "user.email=t@example.com", "commit", "-q", "-m", "second")
        self.git("update-ref", "refs/remotes/origin/main", "HEAD")
        self.write({"packages/a/README.zh.md": "`g`（0.2.0 之后）\n"})
        self.expect(["--check"])
        self.write({"packages/a/README.zh.md": "`g`（0.1.0 之后）\n"})
        self.expect(["--check"], f"file=packages/a/README.zh.md,line=1{wrong}")

    def test_a_release_changes_all_or_nothing(self):
        self.write({"packages/plain/pion.toml": toml("0.2.0")})
        before = self.all()
        self.expect(["plain"])
        self.assertEqual(self.all(), before)
        self.write({"packages/plain/changes/a.md": ENGLISH, "packages/plain/changes/b.md": GOOD})
        before = self.all()
        self.expect(["plain"], "changes/b.md", "README.md::It has no table yet")
        self.assertEqual(self.all(), before)
        self.write({"packages/plain/changes/b.md": ENGLISH, "packages/plain/README.md": page(HEADS["README.md"])})
        self.expect(["plain"])
        self.assertEqual(self.all()["packages/plain/README.md"], page(HEADS["README.md"], *[f"| 0.2.0 {ENGLISH}"] * 2))

    def test_without_the_base_nothing_is_well(self):
        done = subprocess.run([sys.executable, "-B", SCRIPT, "--check", "HEAD^1"], cwd=self.root, capture_output=True)
        self.assertNotEqual(done.returncode, 0)


if __name__ == "__main__":
    unittest.main()
