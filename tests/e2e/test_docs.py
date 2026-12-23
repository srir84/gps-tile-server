"""The links between the documents and into the code (README, docs/, bench/, python/, tools/, examples/)."""
import pathlib
import re

ROOT = pathlib.Path(__file__).resolve().parents[2]
# PROGRESS.md and other files of the developer in the root folder are not part of the repo, so the root's files are named.
DOCS = [ROOT / n for n in ("README.md", "SECURITY.md", "AGENTS.md")] + [
    p for d in ("docs", "bench", "python", "tools", "examples") for p in sorted((ROOT / d).rglob("*.md"))]


def broken_links(doc, text):
    """(number of links to files, number of links to a line, what is wrong) in a document's text."""
    text = re.sub(r"```.*?```", "", text, flags=re.S)
    files = lines = 0
    wrong = []
    for label, to in re.findall(r"\[((?:[^\[\]]|\[[^\]]*\])*)\]\(<?([^)>\s]+)>?(?:\s+\"[^\"]*\")?\)", text):
        if re.match(r"[a-z]+:", to) or to.startswith("#"):
            continue
        path, _, place = to.partition("#")
        files += 1
        target = doc.parent / path
        if not target.exists():
            wrong.append(f"{doc.name}: [{label}] leads to {path}, which does not exist")
            continue
        line = re.fullmatch(r"L(\d+)(?:-L\d+)?", place)
        if not line:
            continue
        lines += 1
        code = target.read_text().split("\n")
        n = int(line[1])
        name = re.match(r"`(\w+)\(\)`", label)
        there = code[n - 1] if n <= len(code) else "(the file is shorter)"
        if n > len(code) or (name and not re.search(rf"\b{name[1]}\(", there)):
            now = [i + 1 for i, l in enumerate(code) if name and re.match(rf"[a-z].*\b{name[1]}\([^;]*$", l)]
            wrong.append(f"{doc.name}: [{label}] leads to line {n} of {path}: {there!r}; it is in line {now}")
    return files, lines, wrong


def test_every_link_in_the_documents_leads_to_what_it_names():
    """catches: a link to a file that was moved or renamed, or to a line of the code that has moved. After step 42 the
    README's link to server_run() was 25 lines off, and only a check that runs in CI noticed."""
    found = [broken_links(d, d.read_text()) for d in DOCS]
    wrong = [w for f in found for w in f[2]]
    assert not wrong, "\n".join(wrong)
    assert sum(f[0] for f in found) >= 150 and sum(f[1] for f in found) >= 5, "the test no longer finds the links"
    # The check itself: a file that isn't there, a line that says something else, and a line after the end.
    bad = "[a](docs/none.md) [`server_run()` in x](src/server.c#L1) [`geo_code()`](src/geo.c#L999999) [b](README.md)"
    files, lines, wrong = broken_links(ROOT / "README.md", bad)
    assert (files, lines, len(wrong)) == (4, 2, 3), wrong
