"""The map page's own files are shrunk by tools/minify.py before they go into the program (step 40). Shrinking must
never change what the page does, so the results are compared by parsers written by others: acorn (the JavaScript
parser inside Node) for the script, Chrome's own CSS and HTML parsers for the rest."""
import importlib.util
import json
import pathlib
import re
import shutil
import subprocess
import sys
import tempfile
import zlib

ROOT = pathlib.Path(__file__).resolve().parents[2]
sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
import browser  # noqa: E402

_spec = importlib.util.spec_from_file_location("minify", ROOT / "tools/minify.py")
minify = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(minify)

# Walks two syntax trees side by side: everything but the positions must be equal, names and written-out values included.
COMPARE = r"""
const acorn = require("internal/deps/acorn/acorn/dist/acorn"), fs = require("fs");
let nodes = 0;
function same(a, b, at) {
  if (Array.isArray(a)) {
    if (!Array.isArray(b) || a.length !== b.length) throw Error(`${at}: ${a.length} parts became ${b && b.length}`);
    return a.forEach((x, i) => same(x, b[i], `${at}[${i}]`));
  }
  if (a === null || typeof a !== "object" || a instanceof RegExp) {
    if (String(a) !== String(b) || typeof a !== typeof b) throw Error(`${at}: ${a} became ${b}`);
    return;
  }
  if (!b || Object.keys(a).join() !== Object.keys(b).join()) throw Error(`${at}: ${a.type} became ${b && b.type}`);
  nodes += "type" in a;
  for (const k of Object.keys(a)) if (k !== "start" && k !== "end") same(a[k], b[k], `${at}.${k}`);
}
const [a, b] = process.argv.slice(-2).map((f) => acorn.parse(fs.readFileSync(f, "utf8"), { ecmaVersion: "latest" }));
same(a, b, "script");
console.log(JSON.stringify({ nodes }));
"""


def compare(before, after):
    """The comparison's counts, or the difference as text."""
    with tempfile.TemporaryDirectory() as tmp:
        tmp = pathlib.Path(tmp)
        (tmp / "a.js").write_text(before, encoding="utf-8")
        (tmp / "b.js").write_text(after, encoding="utf-8")
        (tmp / "compare.cjs").write_text(COMPARE, encoding="utf-8")
        r = subprocess.run(["node", "--expose-internals", str(tmp / "compare.cjs"), str(tmp / "a.js"), str(tmp / "b.js")],
                           capture_output=True, text=True, timeout=60)
    if r.returncode == 0:
        return json.loads(r.stdout)
    return next((ln for ln in r.stderr.splitlines() if "Error" in ln), r.stderr[-300:])


def refused(path, text):
    try:
        minify.minify(path, text)
    except SystemExit as stop:
        return "minify.py: " in str(stop)
    return False


def test_the_shrunk_script_is_the_same_program_to_another_parser():
    """catches: a minifier that drops a line break that ends a statement, joins two operators, reads a division as a regular expression, changes a shader inside a template literal, or renames anything (a renamed TypeError once hid the page's "Tile requests fail" message)"""
    if shutil.which("node") is None:
        return "SKIPPED: no Node"
    source = (ROOT / "www/app.js").read_text(encoding="utf-8")
    small = minify.minify("www/app.js", source)
    result = compare(source, small)
    assert isinstance(result, dict) and result["nodes"] > 10000, result
    assert len(small) < 0.85 * len(source), (len(source), len(small))
    # Hard cases the page may not have today.
    for case in [
        "let a = 1, b = 2\nlet c = a\n++b\nconst r = a / b / c, q = /a[/]b\\/c/g.test('x')",
        "const f = (x) => ({ x, y: x, [x]: 1 }), g = ({ x, y: z = 2, ...rest }) => x + z + rest.x;",
        "function f(count) { const o = { count }; return o.count - -count + +count + `${count}${`${count}`}`; }",
        "function f(e) { for (const t of e) if (t) continue; else break; for (;;); }",
        "function f(a) { return\na }\nfunction g(a, b) { a = b\n;[a, b] = [b, a]\n;(b)\n`x` }",
        "function f(o) { const { a, b: { c } = {}, d = 4 } = o ?? {}; return a?.b?.[c] ? .5 : d ** 2 }",
        "function f(x) { switch (x) { case 'a': { let y = x; return y } default: return { x } } }",
        "const f = async (n) => { try { await n } catch { } finally { n = n in {} ? 1 : 0x1F } }",
        "class A extends B {\n  #n = 1\n  static s = 'a'\n  get\n  x() { return this.#n }\n  async *[Symbol.iterator]() { yield* [1] }\n}",
        "if (a) /b  c/.test(d); while (a) /b/g.exec(c); x = (a) / b / c; y = o.in / 2; z = a[0] / 2",
        "x = 1 .toFixed() + 1..toFixed() + 1.5.toFixed(); r = /a/ in o; s = /a/g instanceof RegExp",
        "a = b < !--c; d = e / /f/.lastIndex; g = h + ++i - --j - -k; l = m-- > n",
        "const shader = `#version 300 es\n  // not a comment  here\n  in vec2 p;  /* nor here */ void main() { gl_Position = vec4(p, ${ z  +  1 }, 1.0); }`",
        "outer: for (const a of b) { for (;;) { continue outer } }\nlabel:;",
        "const s = 'it\\'s  // text', t = \"/* text */  \\\\\", u = `\\`  \\${x}`",
        "class C { async\n*gen() {}\n  get\n*gen2() {}\n  static\n*gen3() {} }",
        "class Tiles {\n  #items = []\n  size\n  *[Symbol.iterator]() { yield* this.#items }\n}",
        "x = 1. in o; y = 0x1F in o; z = 1 in o",
        "const big = 1e1_0, wide = 1_000.5e-1_2 + .5_5, whole = 1_0n",
        "a = b\n** c\nd = e.of / 2 / f.await",
    ]:
        got = compare(case, minify.minify("case.js", case))
        assert isinstance(got, dict), (case, minify.minify("case.js", case), got)
    # What can't be read for certain is refused, not guessed.
    for case in ["function f() {}\n/a  b/.test(c)", "a <!-- b", "a = 'b\nc'", "a = `b", "f(a", "a = 1 @ 2", "\n--> a",
                 "debugger\n/a  b/.test('a b')", "const mid = (i, of) => of / 2 // half-way.\ndraw(mid(1, 8))", "/*! MIT */ a", "x = ++/a  b/.lastIndex", "// note\rx = 7",
                 "// note\u2028x = 7", "/* note\u2029 */ x = 7"]:
        assert refused("case.js", case), case
    # The comparison itself notices each kind of damage.
    for before, after in [
        ("e instanceof TypeError", "e instanceof oc"),
        ("let a = 1\nlet b = a", "let a = 1\nlet b = b"),
        ("(x) => x", "(y) => y"),
        ("const o = { a: 1 }", "const o = { b: 1 }"),
        ("a\n++b", "a++;b"),
        ("class C { async\n*gen() {} }", "class C { async*gen() {} }"),
        ("f(1, 2)", "f(1)"),
        ("a = '1'", "a = 1"),
        ("a = 1.0", "a = 1"),
        ("a = `b  c`", "a = `b c`"),
        ("/a  b/", "/a b/"),
    ]:
        assert isinstance(compare(before, after), str), (before, after)


def test_chrome_reads_the_same_styles_and_page_from_the_shrunk_files():
    """catches: a minifier that joins a descendant selector ("a :hover"), eats a space inside calc() or a font name, drops a rule or a declaration, or changes the page's elements, attributes, words, the space between two of them, or the layout of preformatted text"""
    if not browser.available():
        return "SKIPPED: no Google Chrome"
    css = (ROOT / "www/app.css").read_text(encoding="utf-8")
    html = (ROOT / "www/index.html").read_text(encoding="utf-8")
    tricky = ('a :hover , b>c{width:calc( 1px + 2px );font:1em "A  ;B" , serif}\n/* x{} */ @media (min-width:1px){ p , q{color:red;} }'
              '\ni\u00a0 j { background : url( "a  b" ) ; content : "\\"  \\27 " }')
    read_css = """((text) => { const s = new CSSStyleSheet(); s.replaceSync(text); return [...s.cssRules].map((r) => r.cssText); })(%s)"""
    # Without its comments the page must be the same, line breaks included (they show under "white-space: pre-line");
    # only the spaces around a line break may go, and more than one space counts as one.
    read_html = """((text) => {
      const doc = new DOMParser().parseFromString(text, "text/html"), out = [], comments = [];
      for (const it = doc.createNodeIterator(doc, NodeFilter.SHOW_COMMENT); it.nextNode(); ) comments.push(it.referenceNode);
      comments.forEach((n) => n.remove());
      doc.normalize();
      const walk = (n) => {
        if (n.nodeType === 1) out.push([n.tagName, [...n.attributes].map((a) => [a.name, a.value])]);
        if (n.nodeType === 3) out.push(n.parentElement.closest("pre, textarea") ? n.data : n.data.replace(/ *\\n */g, "\\n").replace(/ +/g, " "));
        n.childNodes.forEach(walk);
      };
      walk(doc.documentElement);
      return out;
    })(%s)"""

    def page(text):
        return chrome.js(read_html % json.dumps(text))

    def rules(text):  # Chrome keeps the spacing inside a custom property's value ("--x: 1, 2"), where it means nothing
        return [re.sub(r'--[\w-]+: [^;"]*', lambda m: m[0].replace(", ", ","), r) for r in chrome.js(read_css % json.dumps(text))]

    with browser.Browser(800, 600) as chrome:
        for text in (css, tricky):
            want = rules(text)
            assert len(want) >= 2 and rules(minify.minify("x.css", text)) == want, (want, rules(minify.minify("x.css", text)))
        assert rules("a b{color:red}") != rules("ab{color:red}") and rules('a{font:1em "A  B"}') != rules('a{font:1em "A B"}')
        small = minify.minify("index.html", html)
        for text in (html, "<title>a <!-- b --> c</title><p>d</p>", "<p>a  b\n   <b>c</b>\n<!-- d\n --><pre>  e\n    f  <!-- g --></pre>\n   <textarea>\n  h\n   i</textarea></p>",
                     "<i>a</i>\n   <i>b</i><!-- c --><i>d</i> <!-- e --> <i>one \n\n   two</i><i title='a\n   b > c' lang=\"<!-- f -->\">g</i>\n\n"):
            want = page(text)
            assert len(want) > 5 and page(minify.minify("x.html", text)) == want, (want, page(minify.minify("x.html", text)))
        for before, after in [("<pre>a\n  b</pre>", "<pre>a\nb</pre>"), ("<i>a</i> <i>b</i>", "<i>a</i><i>b</i>"),
                              ('<i title="<!-- a -->">b</i>', '<i title="">b</i>'), ("a <!-- b -->c", "ac"), ("a\n\nb", "a\nb")]:
            assert page(before) != page(after), before  # the comparison notices
    for path, text in [("x.html", "<script>a\n  b</script>"), ("x.html", "<style>a {}</style>"), ("x.html", "a < b"), ("x.css", "a/* b */.c {}"),
                       ("x.css", ".a\\, b {}"), ("x.css", "a { b: url(c d) }"), ("x.css", "a { b: 'c\n}"),
                       ("x.css", "a{b:URL(/c,/*d*/e)}"), ("x.html", "<p>&<!-- a -->copy;</p>"), ("x.html", "<p>&#1<!-- a -->69;</p>"),
                       ("x.html", "<!--><p>a</p><!-- b -->"), ("x.html", "<!---><p>a</p><!-- b -->"), ("x.html", "<!-- a --!><p>b</p><!-- c -->"),
                       ("x.html", "<iframe><!-- a --></iframe>")]:
        assert refused(path, text), text
    assert len(small) < len(html) and len(minify.minify("x.css", css)) < 0.85 * len(css)


def test_the_program_embeds_the_shrunk_page_and_untouched_leaflet():
    """catches: a build that embeds the readable files (6 KB of the program wasted), or that shrinks Leaflet too (its pinned hash would no longer match)"""
    files = ["src/help.txt", "www/index.html", "www/app.css", "www/app.js", "www/unpack.js", "www/leaflet/leaflet.css", "www/leaflet/leaflet.js"]
    text = subprocess.run(["sh", "tools/embed.sh", *files], cwd=ROOT, capture_output=True, text=True, check=True).stdout
    arrays = [bytes(int(x, 16) for x in re.findall(r"0x([0-9a-f]{2})", body)) for body in re.findall(r"file\d+\[\d*\] = \{(.*?)\};", text, re.S)]
    assert len(arrays) == len(files)
    for name, packed in zip(files, arrays):
        source = (ROOT / name).read_bytes().decode("utf-8")  # as it is: Leaflet's styles have \\r\\n line ends
        want = source if "leaflet" in name or name.endswith(".txt") else minify.minify(name, source)
        assert zlib.decompress(packed).decode("utf-8") == want, name
