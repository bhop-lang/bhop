#!/usr/bin/env python3
"""Check the spec citations of formal/core-t.md against spec/.

1. Every spec reference (a bare section number such as 8.2 or 3.10) names a
   section of spec/. A rule qualifier ("8.2 rule 2", "8.2 rules 1, 2 and 4")
   names a numbered list item of that section. A subsection qualifier
   ("8.2 known types", "8.2, decisions on known types", "3.6 mutable views")
   names a ### heading of that section; inside parentheses, any other
   qualifier must use only words that occur in the section.
2. Every quoted spec sentence ("..." after a reference, or followed by one
   in parentheses) occurs in the cited rule, subsection or section, modulo
   whitespace, line breaks and Markdown links. An ellipsis (... or [...])
   in a quote matches any text in between. Quotes in the statement of a
   question in section 9 (before its *Resolved*) quote the spec as it
   stood when the question was asked, and are not checked.
3. References to this file (written with a section sign or "section N")
   name one of its headings. Markdown links name existing files and
   anchors.
4. Every rule of 8.2 (its numbered rules and the subsection "Decisions on
   known types") is cited by name, and every paragraph and list item of 9.3 is
   cited (by a quote from it, a qualifier whose words occur in it, or a
   diagnostic slug of it next to a 9.3 reference), or is listed out of
   scope in the table of section 8 of core-t.md.

Prints the problems as file:line: message and exits 1, or prints a one-line
summary and exits 0. With -v, also lists the quotes attached to no
reference. An optional argument names another file to check in place of
formal/core-t.md. Uses only the Python standard library.
"""

import glob
import os
import re
import sys

ROOT = os.path.normpath(os.path.join(os.path.dirname(__file__), "..", ".."))
SPEC = os.path.join(ROOT, "spec")
CORE = os.path.join(ROOT, "formal", "core-t.md")

STRUCTURAL = {
    "the", "a", "an", "of", "on", "in", "to", "after", "before", "and",
    "first", "second", "third", "fourth", "last", "paragraph", "paragraphs",
    "table", "row", "rows", "case", "cases", "list", "item", "sentence",
    "bullet", "example", "examples",
}


def stem(w):
    w = w.lower()
    for suf in ("ies", "es", "s"):
        if len(w) > 4 and w.endswith(suf):
            return w[: -len(suf)] + ("y" if suf == "ies" else "")
    return w


def words(text):
    return [stem(w) for w in re.findall(r"[A-Za-z][A-Za-z-]*", text)]


def content_words(text):
    return [w for w in words(text) if w not in STRUCTURAL]


def strip_links(text):
    return re.sub(r"\[([^\]]*)\]\([^)]*\)", r"\1", text)


def norm(text):
    text = strip_links(text)
    text = text.replace("’", "'").replace("*", "")
    return re.sub(r"\s+", " ", text).strip()


def slug(title):
    """GitHub's anchor for a heading."""
    s = title.strip().lower()
    s = re.sub(r"[^\w\- ]", "", s)
    return s.replace(" ", "-")


# ---------------------------------------------------------------------------
# The spec

class Section:
    def __init__(self, num, title, path, line):
        self.num = num
        self.title = title
        self.path = path
        self.line = line
        self.lines = []          # (line number, text), headings included
        self.subs = []           # (title, [(line, text)])
        self.rules = {}          # number -> [(line, text)]
        self.blocks = []         # prose blocks: (line, text)

    def text(self, lines=None):
        return norm("\n".join(t for _, t in (lines or self.lines)))


def load_spec():
    sections = {}
    anchors = {}
    for path in sorted(glob.glob(os.path.join(SPEC, "*.md"))):
        name = os.path.basename(path)
        anchors[name] = set()
        cur = None
        sub = None
        fence = False
        rule = None
        for i, line in enumerate(open(path, encoding="utf-8").read().split("\n"), 1):
            if line.startswith("```"):
                fence = not fence
            m = None if fence else re.match(r"(#+)\s+(.*)", line)
            if m:
                anchors[name].add(slug(m.group(2)))
                h = re.match(r"(\d+\.\d+)\s+(.*)", m.group(2))
                if len(m.group(1)) == 2 and h:
                    cur = Section(h.group(1), h.group(2), name, i)
                    sections[cur.num] = cur
                    sub = None
                elif len(m.group(1)) == 2:
                    cur = None
                elif cur and len(m.group(1)) >= 3:
                    sub = (m.group(2), [])
                    cur.subs.append(sub)
                rule = None
            if cur is None:
                continue
            cur.lines.append((i, line))
            if sub:
                sub[1].append((i, line))
            if fence or m:
                continue
            r = re.match(r"(\d+)\.\s", line)
            if r:
                rule = int(r.group(1))
                cur.rules[rule] = []
            elif line and not line.startswith((" ", "\t")):
                rule = None
            if rule is not None:
                cur.rules[rule].append((i, line))
    for sec in sections.values():
        sec.blocks = prose_blocks(sec.lines)
    return sections, anchors


def prose_blocks(lines):
    """Paragraphs and list items outside code; an introduction that ends in
    ':' before a list or code is not a block of its own."""
    blocks = []
    cur = []
    fence = False

    def close():
        if cur:
            blocks.append((cur[0][0], "\n".join(t for _, t in cur)))
            cur.clear()

    for i, line in lines:
        if line.startswith("```"):
            close()
            fence = not fence
            continue
        if fence or line.startswith("#"):
            close()
            continue
        if not line.strip():
            close()
            continue
        if re.match(r"\s*([-*]|\d+\.)\s", line) and not line.startswith("    "):
            close()
        cur.append((i, line))
    close()
    return [(ln, t) for ln, t in blocks if not t.rstrip().endswith(":")]


# ---------------------------------------------------------------------------
# core-t.md

REF = re.compile(r"(?<![\w.§/#\-])(\d{1,2})\.(\d{1,2})(?![\w]|\.\d)")
OWN = re.compile(r"§\s*(\d+)(?:\.(\d+))?|\b[Ss]ections?\s+(\d+)(?:\.(\d+))?")
QUOTE = re.compile(r'"([^"]+)"|“([^”]+)”')
RULES = re.compile(
    r"\s*,?\s*rules?\s+(\d+)(?!\.\d)((?:\s*,\s*\d+(?!\.\d))*(?:\s*(?:,\s*)?(?:and|to)\s+\d+(?!\.\d))?)")
SLUG = re.compile(r"`([a-z]+(?:-[a-z]+)+)`")


def mask_code(text):
    """Blank inline code spans, keeping offsets."""
    return re.sub(r"`[^`\n]*`", lambda m: " " * len(m.group(0)), text)


class Core:
    def __init__(self, path):
        self.path = path
        self.lines = open(path, encoding="utf-8").read().split("\n")
        self.headings = set()
        for line in self.lines:
            m = re.match(r"#{2,3}\s+(\d+)(?:\.(\d+))?\.?\s", line)
            if m:
                self.headings.add(m.group(1) + ("." + m.group(2) if m.group(2) else ""))
        self.out_of_scope = []   # (line, section, phrase)

    def paragraphs(self):
        """(first line, text, in code, in a question statement, in section)"""
        out = []
        cur = []
        fence = False
        section = None
        question = False

        def close():
            if cur:
                out.append((cur[0][0], "\n".join(t for _, t in cur), fence,
                            question, section))
                cur.clear()

        for i, line in enumerate(self.lines, 1):
            if line.startswith("```"):
                close()
                fence = not fence
                continue
            h = re.match(r"##\s+(\d+)\.", line)
            if h and not fence:
                close()
                section = int(h.group(1))
                continue
            if fence:
                cur.append((i, line))
                close()          # each code line is its own unit
                continue
            if not line.strip() or line.startswith("#"):
                close()
                continue
            if re.match(r"\s*([-*]|\d+\.)\s|\|", line):
                close()
            if section == 9 and re.match(r"\*\*Q\d+\.", line):
                question = True
            if section == 9 and line.startswith("*Resolved*"):
                question = False
            if section == 9 and line.startswith("**The occurs check**"):
                question = False
            cur.append((i, line))
        close()
        return out


def line_of(first, text, pos):
    return first + text.count("\n", 0, pos)


def heading_keys(sec):
    return [(set(content_words(re.sub(r"`[^`]*`", "", t))), t) for t, _ in sec.subs]


def match_heading(sec, phrase):
    """The subsection whose title's words include every content word of
    phrase, or None."""
    cw = set(content_words(phrase))
    if not cw:
        return None
    for keys, title in heading_keys(sec):
        if cw <= keys:
            return title
    return None


def lookahead_heading(sec, rest):
    """The longest run of words at the start of rest that names a
    subsection of sec: (title, length) or None."""
    m = re.match(r"(,\s*)?", rest)
    start = m.end()
    ws = list(re.finditer(r"[A-Za-z][A-Za-z-]*", rest[start:]))
    best = None
    pos = start
    for w in ws[:6]:
        if rest[pos:start + w.start()].strip():
            break
        pos = start + w.end()
        phrase = rest[start:pos]
        if words(w.group(0))[0] in STRUCTURAL:
            continue
        t = match_heading(sec, phrase)
        if t:
            best = (t, pos)
    return best


class Ref:
    def __init__(self, num, pos, end, line):
        self.num = num
        self.pos = pos
        self.end = end
        self.line = line
        self.rules = []
        self.sub = None
        self.words = []          # other qualifier words (in parentheses)


def parse_rules(m):
    nums = [int(m.group(1))] + [int(x) for x in re.findall(r"\d+", m.group(2))]
    if re.search(r"\bto\b", m.group(2)):
        nums = list(range(nums[0], nums[-1] + 1))
    return nums


def paren_depth_item(text, pos):
    """If pos is inside parentheses, the end of the item that starts there
    (at the next , ; : or the closing parenthesis), else None."""
    depth = 0
    for j in range(pos - 1, -1, -1):
        c = text[j]
        if c == ")":
            depth += 1
        elif c == "(":
            if depth == 0:
                break
            depth -= 1
        elif c == "\n" and j < pos - 400:
            return None
    else:
        return None
    depth = 0
    for j in range(pos, len(text)):
        c = text[j]
        if c == "(":
            depth += 1
        elif c == ")":
            if depth == 0:
                return j
            depth -= 1
        elif depth == 0 and c in ",;:\"":
            return j
    return None


def main():
    sections, anchors = load_spec()
    args = [a for a in sys.argv[1:] if a != "-v"]
    verbose = "-v" in sys.argv[1:]
    path = args[0] if args else CORE
    core = Core(path)
    rel = os.path.relpath(path, ROOT)
    if rel.startswith(".."):
        rel = path
    problems = []
    n_refs = 0
    n_quotes = 0
    n_unattributed = 0
    cited_rules = set()           # (section, rule)
    cited_subs = set()            # (section, title)
    covered = {}                  # section -> set of block indexes
    cited_sections = set()

    def problem(line, msg):
        problems.append((line, msg))

    def blocks_with(sec, pred):
        return {k for k, (_, t) in enumerate(sec.blocks) if pred(norm(t))}

    paras = core.paragraphs()
    # The out-of-scope table of section 8.
    for first, text, code, _, section in paras:
        if section == 8 and not code:
            m = re.match(r"\|\s*(\d+\.\d+)\s*\|\s*\"([^\"]+)\"", text)
            if m:
                core.out_of_scope.append((first, m.group(1), m.group(2)))

    for first, text, code, question, section in paras:
        masked = mask_code(text)
        quotes = [m for m in QUOTE.finditer(text) if not code
                  and text.count("`", 0, m.start()) % 2 == 0]
        for m in quotes:
            masked = masked[:m.start()] + " " * (m.end() - m.start()) + masked[m.end():]
        # References to this file.
        for m in OWN.finditer(masked):
            a, b = (m.group(1), m.group(2)) if m.group(1) else (m.group(3), m.group(4))
            key = a + ("." + b if b else "")
            if key not in core.headings:
                problem(line_of(first, text, m.start()),
                        "no section %s in this file" % key)
        own_spans = [(m.start(), m.end()) for m in OWN.finditer(masked)]
        # Links.
        for m in re.finditer(r"\]\(([^)\s]+)\)", "" if code else masked):
            target = m.group(1)
            if re.match(r"[a-z]+:", target):
                continue
            lpath, _, anchor = target.partition("#")
            full = os.path.normpath(os.path.join(os.path.dirname(CORE), lpath)) if lpath else CORE
            if not os.path.exists(full):
                problem(line_of(first, text, m.start()), "no file %s" % target)
            elif anchor and os.path.dirname(full) == SPEC:
                if anchor not in anchors.get(os.path.basename(full), ()):
                    problem(line_of(first, text, m.start()), "no anchor %s" % target)
        # Spec references.
        refs = []
        for m in REF.finditer(masked):
            if any(s <= m.start() < e for s, e in own_spans):
                continue
            before = masked[max(0, m.start() - 8):m.start()]
            if re.search(r"(DESIGN|T|§)\s*$", before):
                continue
            num = "%s.%s" % (m.group(1), m.group(2))
            line = line_of(first, text, m.start())
            n_refs += 1
            sec = sections.get(num)
            if sec is None:
                problem(line, "no spec section %s" % num)
                continue
            cited_sections.add(num)
            ref = Ref(num, m.start(), m.end(), line)
            rest = masked[m.end():]
            r = RULES.match(rest)
            item_end = paren_depth_item(masked, m.end())
            if r:
                ref.rules = parse_rules(r)
                ref.end = m.end() + r.end()
                for k in ref.rules:
                    if k not in sec.rules:
                        problem(line, "%s has no rule %d" % (num, k))
                    else:
                        cited_rules.add((num, k))
            else:
                h = lookahead_heading(sec, rest)
                if h:
                    ref.sub = h[0]
                    ref.end = m.end() + h[1]
                    cited_subs.add((num, h[0]))
            if item_end is not None and not r:
                qual = masked[ref.end:item_end].strip()
                if qual and not ref.sub:
                    t = match_heading(sec, qual)
                    if t:
                        ref.sub = t
                        cited_subs.add((num, t))
                    else:
                        sectext = set(words(sec.text()))
                        missing = [w for w in content_words(qual) if w not in sectext]
                        if missing:
                            problem(line, "%s has no subsection or text matching %r"
                                    % (num, qual))
                        ref.words = content_words(qual)
            # Coverage of 9.3 blocks through qualifier words and slugs.
            if ref.words or ref.sub:
                ws = set(ref.words)
                if ws:
                    covered.setdefault(num, set()).update(blocks_with(
                        sec, lambda t: ws <= set(words(t))))
            if item_end is not None or masked[max(0, m.start() - 2):m.start()].endswith(", "):
                lo = masked.rfind("(", 0, m.start())
                hi = masked.find(")", m.end())
                if lo >= 0 and hi >= 0:
                    for s in SLUG.finditer(text[lo:hi]):
                        sl = s.group(1)
                        covered.setdefault(num, set()).update(
                            blocks_with(sec, lambda t: "`%s`" % sl in t))
            refs.append(ref)
        if code:
            continue
        # Quotes.
        anchor = None            # end of the last reference or attached quote
        for m in quotes:
            q = m.group(1) or m.group(2)
            if q.startswith("(") or any(s <= m.start() < e for s, e in own_spans):
                continue
            line = line_of(first, text, m.start())
            # A quote is attached to the reference or quote just before it,
            # when only a short clause of the same sentence lies between, or
            # to the references in parentheses right after it.
            after = re.match(r"\s*\(", text[m.end():])
            cands = []
            if after:
                close = masked.find(")", m.end())
                cands = [r for r in refs if m.end() < r.pos < close]
            if not cands:
                prev = [r for r in refs if r.end <= m.start()]
                if prev and (anchor is None or prev[-1].end > anchor[0]):
                    anchor = (prev[-1].end, prev[-1])
                if anchor:
                    gap = masked[anchor[0]:m.start()]
                    if (not re.search(r"[.;]\s|[.;]$|\n\n", gap)
                            and len(gap.split()) <= 8):
                        cands = [anchor[1]]
            if not cands:
                n_unattributed += 1
                if verbose:
                    print("%s:%d: unattributed quote %r" % (rel, line, short(q)))
                continue
            anchor = (m.end(), cands[0])
            if question or re.search(r"(instead of|formerly)\s*$", text[:m.start()]):
                continue
            n_quotes += 1
            results = []
            for ref in cands:
                sec = sections[ref.num]
                if ref.rules:
                    scope = [l for k in ref.rules for l in sec.rules.get(k, [])]
                    where = "%s rule %s" % (ref.num, "/".join(map(str, ref.rules)))
                elif ref.sub:
                    scope = next(ls for t, ls in sec.subs if t == ref.sub)
                    where = "%s (%s)" % (ref.num, ref.sub)
                else:
                    scope = sec.lines
                    where = ref.num
                ok, frag = quote_in(q, norm("\n".join(t for _, t in scope)))
                results.append((ok, frag, sec, scope, where))
                if ok:
                    if section != 8:
                        covered.setdefault(ref.num, set()).update(
                            blocks_with(sec, lambda t: quote_in(q, t)[0]))
                    break
            else:
                ok, frag, sec, scope, where = results[0]
                where = " or ".join(r[4] for r in results)
                if scope is not sec.lines and quote_in(q, sec.text())[0]:
                    problem(line, "quote is in %s but not in %s: %r"
                            % (sec.num, where, short(q)))
                else:
                    problem(line, "quote not in %s: %r (from %r)"
                            % (where, short(q), short(frag)))

    # Coverage.
    for k in sorted(sections["8.2"].rules):
        if ("8.2", k) not in cited_rules:
            problem(0, "8.2 rule %d is never cited" % k)
    if not any(n == "8.2" and t.lower() == "decisions on known types"
               for n, t in cited_subs):
        problem(0, "8.2 decisions on known types is never cited")
    s93 = sections["9.3"]
    out = {}
    for line, num, phrase in core.out_of_scope:
        sec = sections.get(num)
        hit = sec and blocks_with(sec, lambda t: quote_in(phrase, t)[0])
        if not hit:
            problem(line, "out-of-scope entry matches no paragraph of %s: %r" % (num, phrase))
            continue
        out.setdefault(num, set()).update(hit)
    n93 = 0
    for k, (ln, t) in enumerate(s93.blocks):
        if k in covered.get("9.3", ()) or k in out.get("9.3", ()):
            n93 += 1
            continue
        problem(0, "9.3 paragraph at spec/%s:%d is never cited: %r"
                % (s93.path, ln, short(norm(t))))
    for k in out.get("9.3", ()):
        if k in covered.get("9.3", ()):
            ln = s93.blocks[k][0]
            problem(0, "9.3 paragraph at spec/%s:%d is cited and listed out of scope"
                    % (s93.path, ln))

    if problems:
        for line, msg in problems:
            print("%s:%d: %s" % (rel, line, msg) if line else "%s: %s" % (rel, msg))
        print("%d problem(s)" % len(problems))
        return 1
    print("trace.py: %d spec references to %d sections, %d quotes checked "
          "(%d unattributed quotes skipped), 8.2 rules and known types cited, "
          "%d of %d paragraphs of 9.3 covered or out of scope"
          % (n_refs, len(cited_sections), n_quotes, n_unattributed, n93, len(s93.blocks)))
    return 0


def short(s, n=70):
    s = re.sub(r"\s+", " ", s)
    return s if len(s) <= n else s[: n - 3] + "..."


def quote_in(quote, text):
    """Whether every fragment of quote, split at ellipses, occurs in text in
    order. Returns (ok, the first fragment that is missing)."""
    frags = [norm(f) for f in re.split(r"\[…\]|\[\.\.\.\]|…|\.\.\.", quote)]
    pos = 0
    for f in frags:
        f = f.strip(" ,")
        if not f:
            continue
        j = text.find(f, pos)
        if j < 0 and f[0].isalpha():
            alt = (f[0].lower() if f[0].isupper() else f[0].upper()) + f[1:]
            j = text.find(alt, pos)
        if j < 0:
            # A quote may end where the spec's sentence ends with a period.
            g = f.rstrip(".")
            j = text.find(g, pos) if g != f else -1
        if j < 0:
            return False, f
        pos = j + len(f)
    return True, ""


if __name__ == "__main__":
    sys.exit(main())
