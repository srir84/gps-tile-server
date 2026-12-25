#!/usr/bin/env python3
# minify.py: drops comments and spacing from the project's own www/*.js, *.css and *.html before tools/embed.sh
# compresses them. A script keeps exactly the same tokens: names are not shortened (it would save 750 bytes after
# compression, and a mistake there changes what the page does). What it can't read for certain, it refuses.
# Leaflet is never passed through here (the page pins its hash).
# Usage: tools/minify.py FILE > OUT      (tests/e2e/test_minify.py checks the results with parsers written by others)
import re
import sys

# After one of these words a "/" starts a regular expression, not a division; after the next ones it depends.
VALUE_AFTER = set("return typeof instanceof case in delete void throw new else do".split())
UNSURE_AFTER = set("of await yield".split())
PUNCT = sorted(
    "{ } ( ) [ ] ; , < > <= >= == != === !== + - * / % ** ++ -- << >> >>> & | ^ ! ~ && || ?? ? ?. : = += -= *= /= %= "
    "**= <<= >>= >>>= &= |= ^= &&= ||= ??= => . ...".split(),
    key=len,
    reverse=True,
)
WORD = re.compile(r"#?[A-Za-z_$][A-Za-z0-9_$]*")
NUMBER = re.compile(r"0[xX][0-9a-fA-F_]+n?|0[bB][01_]+n?|0[oO][0-7_]+n?|(?:[0-9][0-9_]*\.?[0-9_]*|\.[0-9][0-9_]*)(?:[eE][+-]?[0-9][0-9_]*)?n?")
REGEX = re.compile(r"/(?:[^/\\\[\n]|\\.|\[(?:[^\]\\\n]|\\.)*\])+/[a-z]*")
ODD_BREAK = re.compile("[\r\u2028\u2029]")  # these end a line too; the files here only use \n
STRING = re.compile(r"\"(?:[^\"\\\n]|\\(?:\r\n|[\s\S]))*\"|'(?:[^'\\\n]|\\(?:\r\n|[\s\S]))*'")


def refuse(why, src, pos):
    raise SystemExit(f"minify.py: {why}: {src[pos:pos + 40]!r}")


class Token:
    __slots__ = ("kind", "text", "newline", "value_next")

    def __init__(self, kind, text, newline, value_next):
        self.kind, self.text = kind, text
        self.newline = newline  # a line break came before it
        self.value_next = value_next  # a "/" after it: True = starts a regular expression, False = divides, None = can't tell


def punct_at(text, pos=0):
    found = next((p for p in PUNCT if text.startswith(p, pos)), None)
    return "?" if found == "?." and text[pos + 2 : pos + 3].isdigit() else found  # a ?.5 : b


def tokenize(src, pos=0, inside_template=False):
    """Splits JS into tokens. A template literal is a run of 'tpl' text tokens with the code of each ${...} between."""
    out, depth, newline, parens = [], 0, False, []

    def add(kind, text, value_next):
        nonlocal newline
        out.append(Token(kind, text, newline, value_next))
        newline = False

    while pos < len(src):
        c = src[pos]
        prev = out[-1] if out else None
        if c in " \t\r\n":
            newline |= c == "\n"
            pos += 1
        elif src.startswith("//", pos):
            end = src.find("\n", pos)
            pos = len(src) if end < 0 else end
        elif src.startswith("/*", pos):
            end = src.index("*/", pos) + 2
            newline |= "\n" in src[pos:end]
            pos = end
        elif src.startswith("<!--", pos) or (src.startswith("-->", pos) and (newline or prev is None)):
            refuse("an HTML comment inside a script", src, pos)
        elif c in "\"'":
            m = STRING.match(src, pos) or refuse("a string without an end", src, pos)
            add("str", m[0], False)
            pos = m.end()
        elif c == "`":
            start, pos = pos, pos + 1
            while src[pos : pos + 1] != "`":
                if pos >= len(src):
                    refuse("a template literal without an end", src, start)
                if src.startswith("${", pos):
                    add("tpl", src[start : pos + 2], True)
                    code, pos = tokenize(src, pos + 2, True)
                    out += code
                    start = pos  # the closing brace
                    pos += 1
                else:
                    pos += 2 if src[pos] == "\\" else 1
            pos += 1
            add("tpl", src[start:pos], False)
        elif WORD.match(src, pos):
            text = WORD.match(src, pos)[0]
            name = prev is not None and prev.text in (".", "?.")
            add("word", text, None if text in UNSURE_AFTER and not name else text in VALUE_AFTER and not name)
            pos += len(text)
        elif c.isdigit() or (c == "." and src[pos + 1 : pos + 2].isdigit()):
            text = NUMBER.match(src, pos)[0]
            add("num", text, False)
            pos += len(text)
        elif c == "/" and (prev is None or prev.value_next is not False):
            if prev is not None and prev.value_next is None:
                refuse("can't tell a division from a regular expression", src, pos)
            m = REGEX.match(src, pos) or refuse("a regular expression without an end", src, pos)
            add("regex", m[0], False)
            pos = m.end()
        else:
            text = punct_at(src, pos) or refuse("an unknown character", src, pos)
            if c == "/" and newline:  # "debugger", line break, "/a/.test(b)"
                refuse("can't tell a division from a regular expression", src, pos)
            value_next = None if text in ("++", "--") else text != "]"
            if text == "(":  # after "if (...)" a value starts, after "f(...)" one has ended
                words = [t.text for t in out[-3:]]
                parens.append(words[-1:] in (["if"], ["while"], ["for"], ["with"]) and words[-2:-1] not in (["."], ["?."])
                              or words[-2:] == ["for", "await"])
            elif text == ")":
                value_next = parens.pop() if parens else refuse("a bracket too many", src, pos)
            elif text == "{":
                depth += 1
            elif text == "}":
                if depth == 0 and inside_template:
                    return out, pos
                depth -= 1
                value_next = None  # the end of a block or of an object
            add("punct", text, value_next)
            pos += len(text)
    if inside_template or depth != 0 or parens:
        refuse("a bracket or template literal without an end", src, max(0, len(src) - 40))
    return out, pos


def need_space(a, b):
    """Would a and b, written together, be read as something else?"""
    if (a.kind == "tpl" and a.text.endswith("${")) or (b.kind == "tpl" and b.text[0] == "}"):
        return False
    wordy = [c.isalnum() or c in "_$#" for c in (a.text[-1], b.text[0])]
    if wordy[1] and (wordy[0] or a.kind in ("regex", "num")):
        return True  # "in x", "/re/ in x", "1. in x"
    if a.kind == "num" and b.text[0] == ".":
        return True  # "1 .toFixed()"
    if a.kind != "punct":
        return False
    both = a.text + b.text
    return punct_at(both) != a.text or both.startswith(("//", "/*", "<!"))  # "a + +b", "a / /re/", "a < !--b"


def ends_nothing(a, b):
    """True if no statement can end between a and b, so a line break there means nothing."""
    return (a.kind == "punct" and a.text not in (")", "]", "}", "++", "--")) or (
        b.kind == "punct" and b.text not in ("(", "[", "{", "+", "-", "*", "/", "++", "--", "!", "~")
    )  # "*": a class can hold a field named "async" and, on the next line, "*items() {}"


def minify_js(src):
    odd = ODD_BREAK.search(src)
    if odd:
        refuse("a line break that isn't \\n", src, odd.start())
    toks, _ = tokenize(src)
    out = []
    for i, t in enumerate(toks):
        if i and t.newline and not ends_nothing(toks[i - 1], t):
            out.append("\n")
        elif i and need_space(toks[i - 1], t):
            out.append(" ")
        out.append(t.text)
    small = "".join(out) + "\n"
    again, _ = tokenize(small)
    if [(t.kind, t.text) for t in again] != [(t.kind, t.text) for t in toks]:
        raise SystemExit("minify.py: the shrunk script doesn't read back as the same tokens")
    return small


def minify_css(src):
    if "\0" in src:
        refuse("a NUL", src, src.index("\0"))
    strings = []

    def keep(m):  # strings are set aside; a comment between two things is a space, or nothing next to one
        if m[0][0] != "/":
            strings.append(m[0])
            return f"\0{len(strings) - 1}\0"
        before, after = src[m.start() - 1 : m.start()], src[m.end() : m.end() + 1]
        edges = " \n;{},"
        if not (before in edges or after in edges):  # "" (the start or end of the file) is in every string
            refuse("a comment inside a selector or value", src, m.start())
        return ""

    css = re.sub(r"\"(?:[^\"\\\n]|\\[\s\S])*\"|'(?:[^'\\\n]|\\[\s\S])*'|/\*[\s\S]*?\*/", keep, src)
    odd = re.search(r"[\\\r\t\f\"']|/\*|url\((?![ \n]*\0)", css, re.I)  # what the lines below would not read right
    if odd:
        refuse("an escape, an unquoted url() or an odd space or quote", css, odd.start())
    css = re.sub(r" ?([{};,]) ?", r"\1", re.sub("[ \n]+", " ", css))
    # "name: value" inside a declaration block only, so the selector "a :hover" is never touched.
    css = re.sub(r"\{([^{}]*)\}", lambda m: "{" + re.sub(r"(^|;)([-a-zA-Z0-9]+) ?: ?", r"\1\2:", m[1]).rstrip(";") + "}", css)
    return re.sub("\0(\\d+)\0", lambda m: strings[int(m[1])], css).strip(" ") + "\n"


# A comment; an element whose text is kept as it is; a tag; text. A tag's quoted values may hold anything, "<!--" too, and
# in a title that is text as well.
HTML = re.compile(
    r"(?P<comment><!--.*?-->)|(?P<kept><(?P<name>pre|textarea|title)\b.*?</(?P=name)\s*>)"
    r"|(?P<tag><[a-zA-Z/!](?:[^\"'>]|\"[^\"]*\"|'[^']*')*>)|(?P<text>[^<]+)",
    re.S | re.I,
)


def minify_html(src):
    found = re.search(r"<(?:style|xmp|iframe|noembed|noframes|plaintext)\b|<script(?![^>]*\ssrc=)|<!---?>|--!>|[\r\t\f]", src, re.I)
    if found:
        refuse("an inline script or other text that isn't HTML, a comment that ends oddly, or an odd space", src, found.start())
    out, pos = [], 0
    while pos < len(src):
        m = HTML.match(src, pos) or refuse("a '<' that starts nothing", src, pos)
        if m["text"]:  # indentation only: blank lines show in an element styled "white-space: pre-line"
            out.append(re.sub(" *\n *", "\n", m[0]))
        elif not m["comment"]:
            out.append(m[0])
        elif re.search(r"&#?\w*$", "".join(out[-1:])):
            refuse("a comment inside what would read as a character like &copy;", src, pos)
        pos = m.end()
    return "".join(out)


def minify(path, text):
    kinds = {"js": minify_js, "css": minify_css, "html": minify_html}
    kind = kinds.get(path.rsplit(".", 1)[-1])
    if kind is None:
        raise SystemExit(f"minify.py: no rule for {path}")
    notice = re.search(r"/\*!|@license|@preserve", text)
    if notice:
        refuse("a licence notice, which must not be dropped", text, notice.start())
    return kind(text) if text.strip() else text


def main():
    if len(sys.argv) != 2:
        raise SystemExit("usage: tools/minify.py FILE.js|FILE.css|FILE.html > OUT")
    with open(sys.argv[1], encoding="utf-8", newline="") as f:
        sys.stdout.buffer.write(minify(sys.argv[1], f.read()).encode("utf-8"))


if __name__ == "__main__":
    main()
