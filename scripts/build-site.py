#!/usr/bin/env python3
"""Build the QFuse site from the repository's own Markdown: a project page, the
codelab as one page per step, every guide, and an index of the recorded test
runs. Standard library only; the output is plain static files.

  python3 scripts/build-site.py [OUTPUT]        (default build/site)

The Markdown converter covers what the guides use: headings, paragraphs,
lists (nested by indentation), fenced code, tables, block quotes, emphasis,
inline code, links and images. Links between guides become links between
pages; links to docs/proof/ become links to the copies published beside them.
"""
from pathlib import Path
import html
import json
import re
import shutil
import sys

ROOT = Path(__file__).resolve().parents[1]
OUT = Path(sys.argv[1]) if len(sys.argv) > 1 else ROOT / 'build' / 'site'
REPO = 'https://github.com/gowtham0992/qfuse'
GUIDE = ROOT / 'docs' / 'guide'
PROOF = ROOT / 'docs' / 'proof'

# Guides in reading order, with the short title used in navigation.
GUIDES = [
    ('codelab', 'Codelab'),
    ('usage', 'Usage'),
    ('build', 'Build and deploy'),
    ('porting', 'Porting'),
    ('profile', 'Supported profile'),
    ('architecture', 'Architecture'),
    ('verification', 'Verification'),
    ('measurement', 'Measurement'),
    ('security', 'Security'),
    ('live-workflow', 'Live workflow'),
    ('reproduce', 'Reproduce'),
    ('background', 'Background'),
    ('ai-workflow', 'How it was built'),
]


# ---------------------------------------------------------------- markdown --

def slug(text):
    text = re.sub(r'<[^>]+>', '', text)
    text = re.sub(r'[`*_]', '', text).lower()
    return re.sub(r'[^a-z0-9]+', '-', text).strip('-')


class Links:
    """Rewrites Markdown link targets for the page being built. DEPTH is how
    many directories below the site root the page sits."""

    def __init__(self, depth, step_pages=None):
        self.up = '../' * depth
        self.steps = step_pages or {}

    def __call__(self, target):
        if re.match(r'^[a-z]+:', target) or target.startswith('#'):
            return target
        path, _, anchor = target.partition('#')
        anchor = '#' + anchor if anchor else ''
        name = Path(path).name
        if path.startswith('../proof/') or path.startswith('docs/proof/'):
            return self.up + 'proof/' + name + anchor
        if path.startswith('../assets/') or path.startswith('docs/assets/'):
            return self.up + 'assets/' + name
        if name.endswith('.md') and (path.startswith('docs/guide/') or '/' not in path):
            page = name[:-3]
            if page == 'codelab':
                if anchor and anchor[1:] in self.steps:
                    return self.up + 'codelab/' + self.steps[anchor[1:]] + '.html'
                return self.up + 'codelab/index.html'
            if page in dict(GUIDES):
                return self.up + 'guide/' + page + '.html' + anchor
        # Anything else (source files, the README) lives in the repository.
        clean = re.sub(r'^(\.\./)+', '', path)
        if path.startswith('../'):
            clean = 'docs/' + clean if not clean.startswith(('docs/', 'scripts/', 'src/', 'tests/', 'patches/')) else clean
        return REPO + '/blob/main/' + clean + anchor


def inline(text, links):
    """Inline Markdown to HTML. Code spans are cut out first so that nothing
    inside them is interpreted."""
    spans = []

    def keep(m):
        spans.append('<code>' + html.escape(m.group(1) or m.group(2)) + '</code>')
        return '\x00%d\x00' % (len(spans) - 1)

    text = re.sub(r'``\s?(.+?)\s?``|`([^`]+)`', keep, text)
    # Raw inline HTML the guides use (<sub>, <br>, <kbd>) is kept; the rest escaped.
    allowed = re.compile(r'</?(sub|sup|br|kbd|em|strong)\s*/?>')
    parts, last = [], 0
    for m in allowed.finditer(text):
        parts.append(html.escape(text[last:m.start()], quote=False))
        parts.append(m.group(0))
        last = m.end()
    parts.append(html.escape(text[last:], quote=False))
    text = ''.join(parts)
    text = re.sub(r'!\[([^\]]*)\]\(([^)\s]+)\)',
                  lambda m: '<img src="%s" alt="%s">' % (html.escape(links(html.unescape(m.group(2)))), m.group(1)), text)
    text = re.sub(r'\[([^\]]+)\]\(([^)\s]+)\)',
                  lambda m: '<a href="%s">%s</a>' % (html.escape(links(html.unescape(m.group(2)))), m.group(1)), text)
    text = re.sub(r'(?<![\w<"\'=>/])(https?://[^\s<)"]+)', lambda m: '<a href="%s">%s</a>' % (m.group(1), m.group(1)), text)
    text = re.sub(r'\*\*(.+?)\*\*', r'<strong>\1</strong>', text)
    text = re.sub(r'(?<![\w*])\*([^*\s][^*]*?)\*(?![\w*])', r'<em>\1</em>', text)
    text = re.sub(r'(?<![\w_])_([^_\s][^_]*?)_(?![\w_])', r'<em>\1</em>', text)
    return re.sub(r'\x00(\d+)\x00', lambda m: spans[int(m.group(1))], text)


def markdown(source, links, heading_shift=0):
    """Block-level Markdown to HTML. Returns (html, headings) where headings
    is a list of (level, text, id) for the page's table of contents."""
    lines = source.split('\n')
    out, headings, i = [], [], 0
    used = set()

    def heading_id(text):
        base = slug(text) or 'section'
        hid, n = base, 2
        while hid in used:
            hid, n = '%s-%d' % (base, n), n + 1
        used.add(hid)
        return hid

    def flush_paragraph(buffer):
        if buffer:
            out.append('<p>' + inline(' '.join(s.strip() for s in buffer), links) + '</p>')
            buffer.clear()

    paragraph = []
    run = None      # set by an HTML comment such as <!-- run: qnx --> before a fence
    while i < len(lines):
        line = lines[i]
        stripped = line.strip()
        comment = re.match(r'^<!--\s*(.*?)\s*-->$', stripped)
        if comment:
            flush_paragraph(paragraph)
            m = re.match(r'run:\s*(.+)$', comment.group(1))
            run = m.group(1) if m else run
            i += 1
            continue
        fence = re.match(r'^(\s*)(```+|~~~+)\s*([\w+-]*)', line)
        if fence:
            flush_paragraph(paragraph)
            marker, lang, indent = fence.group(2), fence.group(3), len(fence.group(1))
            body, i = [], i + 1
            while i < len(lines) and not lines[i].strip().startswith(marker):
                body.append(lines[i][indent:] if lines[i][:indent].strip() == '' else lines[i])
                i += 1
            i += 1
            out.append(code_block('\n'.join(body), lang, run))
            run = None
            continue
        if not stripped:
            flush_paragraph(paragraph)
            i += 1
            continue
        h = re.match(r'^(#{1,6})\s+(.*?)\s*#*$', line)
        if h:
            flush_paragraph(paragraph)
            level = min(6, len(h.group(1)) + heading_shift)
            text = h.group(2)
            hid = heading_id(text)
            headings.append((level, text, hid))
            out.append('<h%d id="%s">%s<a class="anchor" href="#%s" aria-label="Link to this section">#</a></h%d>'
                       % (level, hid, inline(text, links), hid, level))
            i += 1
            continue
        if stripped.startswith('|') and i + 1 < len(lines) and re.match(r'^\s*\|?\s*:?-{2,}', lines[i + 1]):
            flush_paragraph(paragraph)

            def cells(row):
                row = row.strip().strip('|')
                return [c.strip() for c in re.split(r'(?<!\\)\|', row)]
            head = cells(line)
            aligns = []
            for spec in cells(lines[i + 1]):
                aligns.append('right' if spec.endswith(':') and not spec.startswith(':') else
                              'center' if spec.startswith(':') and spec.endswith(':') else '')
            i += 2
            rows = []
            while i < len(lines) and lines[i].strip().startswith('|'):
                rows.append(cells(lines[i]))
                i += 1

            def cell(tag, text, n):
                style = ' style="text-align:%s"' % aligns[n] if n < len(aligns) and aligns[n] else ''
                return '<%s%s>%s</%s>' % (tag, style, inline(text.replace('\\|', '|'), links), tag)
            table = ['<div class="table"><table><thead><tr>']
            table += [cell('th', t, n) for n, t in enumerate(head)]
            table.append('</tr></thead><tbody>')
            for r in rows:
                table.append('<tr>' + ''.join(cell('td', t, n) for n, t in enumerate(r)) + '</tr>')
            table.append('</tbody></table></div>')
            out.append(''.join(table))
            continue
        if stripped.startswith('>'):
            flush_paragraph(paragraph)
            quote = []
            while i < len(lines) and lines[i].strip().startswith('>'):
                quote.append(re.sub(r'^\s*>\s?', '', lines[i]))
                i += 1
            inner, _ = markdown('\n'.join(quote), links)
            out.append('<blockquote>' + inner + '</blockquote>')
            continue
        item = re.match(r'^(\s*)([-*+]|\d+[.)])\s+(.*)$', line)
        if item and not paragraph:
            i = list_block(lines, i, out, links)
            continue
        if re.match(r'^\s*(<details|</details|<summary|<p\b|</p>|<img|<div|</div>)', line):
            flush_paragraph(paragraph)
            out.append(rewrite_html(line, links))
            i += 1
            continue
        paragraph.append(line)
        i += 1
    flush_paragraph(paragraph)
    return '\n'.join(out), headings


def rewrite_html(fragment, links):
    return re.sub(r'(src|href)="([^"]+)"', lambda m: '%s="%s"' % (m.group(1), html.escape(links(m.group(2)))), fragment)


def list_block(lines, i, out, links):
    """A list, with items continued by indented lines and nested lists."""
    first = re.match(r'^(\s*)([-*+]|\d+[.)])\s+', lines[i])
    base = len(first.group(1))
    ordered = first.group(2)[0].isdigit()
    start = int(re.match(r'\d+', first.group(2)).group(0)) if ordered else 1
    items = []
    while i < len(lines):
        m = re.match(r'^(\s*)([-*+]|\d+[.)])\s+(.*)$', lines[i])
        if m and len(m.group(1)) == base:
            items.append([m.group(3)])
            i += 1
            continue
        if not lines[i].strip():
            # A blank line ends the list unless the next line continues it.
            nxt = lines[i + 1] if i + 1 < len(lines) else ''
            nm = re.match(r'^(\s*)([-*+]|\d+[.)])\s+', nxt)
            if (nm and len(nm.group(1)) >= base) or (nxt.startswith(' ' * (base + 2)) and nxt.strip()):
                items[-1].append('')
                i += 1
                continue
            break
        indent = len(lines[i]) - len(lines[i].lstrip())
        if indent > base and items:
            items[-1].append(lines[i][base + 2:] if indent >= base + 2 else lines[i].strip())
            i += 1
            continue
        break
    tag = 'ol' if ordered else 'ul'
    attrs = ' start="%d"' % start if ordered and start != 1 else ''
    out.append('<%s%s>' % (tag, attrs))
    for item in items:
        text = '\n'.join(item)
        if '\n' in text.strip() and (re.search(r'^\s*([-*+]|\d+[.)])\s', text, re.M) or '```' in text or '\n\n' in text):
            body, _ = markdown(text, links)
            body = re.sub(r'^<p>(.*?)</p>', r'\1', body, count=1, flags=re.S) if '\n\n' not in text.strip() else body
        else:
            body = inline(' '.join(s.strip() for s in item if s.strip()), links)
        out.append('<li>' + body + '</li>')
    out.append('</%s>' % tag)
    return i


# ------------------------------------------------------------- code blocks --

def highlight(text, kind, lang):
    out = html.escape(text)
    if kind in ('host', 'qnx', 'shell'):
        # Comments only when "# " follows whitespace, so "#define" in a heredoc stays code.
        out = re.sub(r'(^|(?<=\s))(#\s.*)$', r'<span class="c">\2</span>', out, flags=re.M)
    elif lang == 'c':
        out = re.sub(r'^(#\w+)', r'<span class="p">\1</span>', out, flags=re.M)
    elif kind == 'error':
        out = re.sub(r'(error:.*)$', r'<span class="e">\1</span>', out, flags=re.M)
    return out


def code_block(text, lang, run):
    if text.lstrip().startswith('Linux:') and '\nQNX:' in text:
        return diagram()
    shell = lang in ('sh', 'bash', 'console', 'shell')
    if run == 'host':
        kind, tag, sub = 'host', 'Host', 'Linux x86_64, SDP 8.0 sourced'
    elif run == 'qnx':
        kind, tag, sub = 'qnx', 'QNX target', 'root shell'
    elif run == 'error':
        kind, tag, sub = 'error', 'Output', 'the build stops here'
    elif run and run.startswith('file:'):
        kind, tag, sub = 'file', 'Edit', run[5:].strip()
    elif shell:
        kind, tag, sub = 'shell', 'Shell', ''
    elif lang in ('text', ''):
        kind, tag, sub = 'out', 'Output', ''
    else:
        kind, tag, sub = 'file', lang.upper() if len(lang) < 4 else lang, ''
    copy = ' data-copy' if kind in ('host', 'qnx', 'shell', 'file') else ''
    return ('<figure class="code k-%s"%s><figcaption><span class="tag">%s</span>%s</figcaption>'
            '<pre><code>%s</code></pre></figure>') % (
        kind, copy, tag, '<span class="sub">%s</span>' % html.escape(sub) if sub else '', highlight(text, kind, lang))


def diagram():
    """The two request paths, drawn twice: wide for desktop, tall for phones."""
    def node(x, y, w, h, label, hot=False):
        return ('<g class="node%s"><rect x="%d" y="%d" width="%d" height="%d" rx="3"/>'
                '<text x="%d" y="%d" text-anchor="middle">%s</text></g>') % (
            ' hot' if hot else '', x, y, w, h, x + w // 2, y + h // 2 + 5, html.escape(label))

    def edge(x1, y1, x2, y2, mark, hot=False):
        return '<line class="edge%s" x1="%d" y1="%d" x2="%d" y2="%d" marker-end="url(#%s)"/>' % (
            ' hot' if hot else '', x1, y1, x2, y2, mark + ('h' if hot else ''))

    def markers(prefix):
        return ''.join('<marker id="%s%s" viewBox="0 0 10 10" refX="9" refY="5" markerWidth="6" markerHeight="6" '
                       'orient="auto"><path d="M0,0L10,5L0,10z" class="ah%s"/></marker>' % (prefix, s, c)
                       for s, c in (('', ''), ('h', ' hot')))

    linux = ['application', 'kernel VFS', 'fuse.ko', '/dev/fuse', 'libfuse', 'your callbacks']
    wide = ['<svg class="dg dg-wide" viewBox="0 0 1000 250" role="img" aria-labelledby="dg-t"><title id="dg-t">'
            'On Linux a request passes through the kernel VFS, fuse.ko and /dev/fuse to libfuse; on QNX the '
            'microkernel delivers it as a message straight to QFuse. The filesystem callbacks are the same code.</title>',
            '<defs>%s</defs>' % markers('w'),
            '<rect class="zone" x="226" y="8" width="452" height="100" rx="3"/><text class="zl" x="238" y="27">KERNEL</text>',
            '<text class="lab" x="0" y="67">LINUX</text><text class="lab" x="0" y="197">QNX 8.0</text>',
            '<line class="sep" x1="0" y1="138" x2="1000" y2="138"/>']
    for n, label in enumerate(linux):
        x = 90 + 150 * n
        wide.append(node(x, 40, 128, 44, label, hot=n == 5))
        if n:
            wide.append(edge(x - 22, 62, x - 2, 62, 'w'))
    wide += [node(90, 170, 128, 44, 'application'), node(690, 170, 128, 44, 'QFuse', True),
             node(840, 170, 128, 44, 'your callbacks', True), edge(218, 192, 688, 192, 'w', True), edge(818, 192, 838, 192, 'w'),
             '<text class="say" x="454" y="181" text-anchor="middle">MsgSend(): the microkernel delivers the request</text>',
             '<text class="hush" x="454" y="214" text-anchor="middle">no kernel module, no /dev/fuse, no shared daemon</text>',
             '<text class="hush" x="904" y="238" text-anchor="middle">same source as on Linux</text></svg>']
    tall = ['<svg class="dg dg-tall" viewBox="0 0 340 520" role="img" aria-labelledby="dg-t2"><title id="dg-t2">'
            'The same comparison, drawn as two columns.</title>', '<defs>%s</defs>' % markers('t'),
            '<text class="lab" x="93" y="22" text-anchor="middle">LINUX</text>',
            '<text class="lab" x="250" y="22" text-anchor="middle">QNX 8.0</text>',
            '<rect class="zone" x="8" y="108" width="160" height="224" rx="3"/>',
            '<text class="zl" transform="translate(20 220) rotate(-90)" text-anchor="middle">KERNEL</text>']
    for n, label in enumerate(linux):
        y = 40 + 80 * n
        tall.append(node(26, y, 134, 40, label, hot=n == 5))
        if n:
            tall.append(edge(93, y - 40, 93, y - 2, 't'))
    tall += [node(180, 40, 140, 40, 'application'), node(180, 360, 140, 40, 'QFuse', True),
             node(180, 440, 140, 40, 'your callbacks', True), edge(250, 80, 250, 358, 't', True),
             edge(250, 400, 250, 438, 't'),
             '<rect class="mask" x="186" y="196" width="128" height="62"/>',
             '<text class="say" x="250" y="214" text-anchor="middle">MsgSend()</text>',
             '<text class="hush" x="250" y="232" text-anchor="middle">the microkernel</text>',
             '<text class="hush" x="250" y="249" text-anchor="middle">delivers it</text>',
             '<text class="hush" x="250" y="504" text-anchor="middle">same source as on Linux</text></svg>']
    return ('<figure class="diagram">%s%s<figcaption>Linux needs a kernel module to hand requests to a user process. '
            'On QNX every filesystem already is a user process, so QFuse answers the message directly.</figcaption></figure>') % (
        ''.join(wide), ''.join(tall))


# ------------------------------------------------------------------ layout --

FONTS = ('<link rel="preconnect" href="https://fonts.googleapis.com"><link rel="preconnect" href="https://fonts.gstatic.com" crossorigin>'
         '<link rel="stylesheet" href="https://fonts.googleapis.com/css2?family=IBM+Plex+Mono:wght@400;500;600'
         '&amp;family=IBM+Plex+Sans:wght@400;500;600;700&amp;display=swap">')

CSS = r'''
:root{--sans:"IBM Plex Sans",system-ui,-apple-system,"Segoe UI",sans-serif;--mono:"IBM Plex Mono",ui-monospace,"SF Mono",Menlo,Consolas,monospace;
--paper:#f6f7f5;--surface:#ffffff;--ink:#0b1118;--text:#27323c;--muted:#56636e;--faint:#66727d;--line:#dde2e0;--line-strong:#c3cbcf;
--accent:#0f766e;--accent-ink:#0b5c55;--accent-soft:#e1f1ed;--amber:#b45309;--amber-soft:#fbefdf;--grid:rgba(11,17,24,.055);
--term:#0b1118;--term-line:#1d2833;--term-text:#d3dde5;--term-dim:#7f919f;--term-teal:#70e5cf;--term-amber:#f5b041;--term-slate:#a9bccc;
--top:60px;--r:3px;
color-scheme:light}
:root[data-theme="dark"]{color-scheme:dark;--paper:#0a0f14;--surface:#0f171e;--ink:#eef3f6;--text:#cdd7de;--muted:#9eacb7;--faint:#8794a0;
--line:#1c2731;--line-strong:#2b3a46;--accent:#5fd3bf;--accent-ink:#8ee7d7;--accent-soft:#0f2b27;--amber:#f5b041;--amber-soft:#2a1f0e;
--grid:rgba(255,255,255,.035);--term:#060a0e;--term-line:#18222c}
*{box-sizing:border-box}html{-webkit-text-size-adjust:100%;scroll-padding-top:calc(var(--top) + 16px)}
body{margin:0;background:var(--paper);color:var(--text);font:400 17px/1.65 var(--sans);-webkit-font-smoothing:antialiased;text-rendering:optimizeLegibility}
::selection{background:var(--accent-soft);color:var(--ink)}
a{color:var(--accent-ink);text-decoration-color:color-mix(in srgb,currentColor 40%,transparent);text-underline-offset:.2em;text-decoration-thickness:1px}
a:hover{text-decoration-color:currentColor}
:focus-visible{outline:2px solid var(--accent);outline-offset:3px;border-radius:2px}
.skip{position:absolute;left:-999px;top:8px;background:var(--ink);color:var(--paper);padding:8px 12px;z-index:20}.skip:focus{left:8px}
code,pre,kbd{font-family:var(--mono)}
:not(pre)>code{font-size:.84em;background:var(--surface);border:1px solid var(--line);padding:.08em .36em;border-radius:var(--r);color:var(--ink);overflow-wrap:anywhere}
.label{font:500 12px/1.4 var(--mono);letter-spacing:.09em;text-transform:uppercase;color:var(--faint);margin:0}
.label b{font-weight:500;color:var(--accent)}
.wrap{max-width:1240px;margin:0 auto;padding:0 32px}

/* header */
.top{position:sticky;top:0;z-index:10;height:var(--top);background:color-mix(in srgb,var(--paper) 86%,transparent);
backdrop-filter:saturate(1.4) blur(10px);-webkit-backdrop-filter:saturate(1.4) blur(10px);border-bottom:1px solid var(--line)}
.top-in{max-width:1240px;margin:0 auto;height:100%;display:flex;align-items:center;gap:36px;padding:0 32px}
.brand{display:flex;align-items:center;gap:10px;text-decoration:none;color:var(--ink)}
.brand img{width:26px;height:26px;display:block}.brand b{font-weight:600;font-size:18px;letter-spacing:-.01em}
.brand small{font:500 11px var(--mono);letter-spacing:.06em;color:var(--faint);text-transform:uppercase;margin-left:2px}
.top nav{display:flex;gap:4px}
.top nav a{font-size:15px;color:var(--muted);text-decoration:none;padding:6px 10px;border-radius:var(--r)}
.top nav a:hover{color:var(--ink);background:color-mix(in srgb,var(--ink) 5%,transparent)}
.top nav a[aria-current]{color:var(--ink);box-shadow:inset 0 -2px 0 var(--accent);border-radius:0}
.gh{margin-left:auto;font:500 13px var(--mono);color:var(--muted);text-decoration:none;display:flex;align-items:center;gap:8px}
.gh:hover{color:var(--ink)}
.theme{margin-left:14px;width:34px;height:34px;display:grid;place-items:center;color:var(--muted);background:transparent;border:1px solid var(--line);border-radius:var(--r);cursor:pointer}
.theme:hover{color:var(--ink);border-color:var(--line-strong)}.theme svg{width:16px;height:16px;fill:none;stroke:currentColor;stroke-width:1.6;stroke-linecap:round}
.theme .moon,:root[data-theme="dark"] .theme .sun{display:none}:root[data-theme="dark"] .theme .moon{display:block}.gh svg{width:18px;height:18px;fill:currentColor}

/* buttons */
.btn{display:inline-flex;align-items:center;gap:10px;font:500 15px/1 var(--sans);padding:13px 18px;border-radius:var(--r);
text-decoration:none;color:var(--ink);border:1px solid var(--line-strong);background:transparent;cursor:pointer}
.btn:hover{border-color:var(--ink)}
.btn.primary{background:var(--ink);border-color:var(--ink);color:var(--paper)}
.btn.primary:hover{background:var(--accent-ink);border-color:var(--accent-ink)}
.btn small{font:500 12px var(--mono);opacity:.7}
.btn .arr{transition:transform .18s ease-out}.btn:hover .arr{transform:translateX(3px)}

/* hero */
.band{position:relative;border-bottom:1px solid var(--line);overflow:hidden}
.band::before{content:"";position:absolute;inset:0;background-image:linear-gradient(var(--grid) 1px,transparent 1px),linear-gradient(90deg,var(--grid) 1px,transparent 1px);
background-size:32px 32px;-webkit-mask-image:radial-gradient(ellipse 80% 90% at 75% 45%,#000 30%,transparent 78%);mask-image:radial-gradient(ellipse 80% 90% at 75% 45%,#000 30%,transparent 78%);pointer-events:none}
.hero{position:relative;display:grid;grid-template-columns:minmax(0,.92fr) minmax(0,1.08fr);gap:64px;align-items:center;padding:88px 32px 96px;max-width:1240px;margin:0 auto}
.display{font:600 clamp(44px,6vw,78px)/1.0 var(--sans);letter-spacing:-.04em;color:var(--ink);margin:20px 0 28px}
.display em{font-style:normal;color:var(--accent)}
.lede{font-size:20px;line-height:1.55;color:var(--muted);max-width:33rem;margin:0}
.lede code{font-size:.8em}
.cta{display:flex;flex-wrap:wrap;gap:12px;margin:36px 0 28px}
.specs{display:flex;flex-wrap:wrap;gap:6px 18px;font:500 12px var(--mono);color:var(--faint);letter-spacing:.04em;margin:0;padding:0;list-style:none}
.specs li::before{content:"";display:inline-block;width:6px;height:6px;background:var(--accent);margin-right:8px;vertical-align:1px}

/* terminal */
.term{background:var(--term);border:1px solid var(--term-line);border-radius:6px;color:var(--term-text);
box-shadow:0 40px 80px -40px rgba(6,10,14,.55),0 1px 0 rgba(255,255,255,.04) inset;min-width:0}
.term-bar{display:flex;align-items:center;gap:12px;height:40px;padding:0 10px 0 16px;border-bottom:1px solid var(--term-line);font:500 12px var(--mono);color:var(--term-dim)}
.term-bar .live{width:7px;height:7px;border-radius:50%;background:var(--term-dim)}
.term.playing .live{background:var(--term-teal);box-shadow:0 0 0 4px rgba(112,229,207,.15)}
.term-bar .where{white-space:nowrap;overflow:hidden;text-overflow:ellipsis}
.term-bar .ctl{margin-left:auto;display:flex;gap:4px}
.term-bar button{font:500 12px var(--mono);color:var(--term-text);background:transparent;border:1px solid var(--term-line);border-radius:var(--r);padding:5px 10px;cursor:pointer}
.term-bar button:hover{border-color:var(--term-dim)}
.term-body{height:452px;overflow:auto;padding:18px 18px 22px;font:400 13px/1.62 var(--mono);white-space:pre-wrap;overflow-wrap:anywhere;scrollbar-width:thin;scrollbar-color:var(--term-line) transparent}
.ln{min-height:1.62em}.ln.ch{color:var(--term-dim);margin:18px 0 6px}.ln.ch:first-child{margin-top:0}
.ln.ch::before{content:"# "}
.cmd .p{color:var(--term-slate);user-select:none}.cmd.w-qnx .p{color:var(--term-teal)}
.cmd .t{color:#fff}.cmd.fault .t{color:var(--term-amber)}
.out{color:color-mix(in srgb,var(--term-text) 82%,transparent)}.out.ok{color:var(--term-teal)}.out.fault{color:var(--term-amber)}
.caret{display:inline-block;width:.6em;height:1.15em;background:var(--term-teal);vertical-align:-.22em;margin-left:1px}
@media (prefers-reduced-motion:no-preference){.caret{animation:blink 1.05s steps(1) infinite}.term.playing .live{animation:pulse 1.6s ease-out infinite}}
@keyframes blink{50%{opacity:0}}@keyframes pulse{50%{box-shadow:0 0 0 7px rgba(112,229,207,0)}}
.term-cap{font:400 12px/1.5 var(--mono);color:var(--faint);margin:14px 2px 0}
.term-cap a{color:var(--muted)}

/* facts */
.facts{display:grid;grid-template-columns:repeat(4,minmax(0,1fr));border-bottom:1px solid var(--line)}
.facts div{padding:34px 28px 36px;border-left:1px solid var(--line)}.facts div:first-child{border-left:0;padding-left:0}
.facts b{display:block;font:600 52px/1 var(--sans);letter-spacing:-.04em;color:var(--ink);font-variant-numeric:tabular-nums}
.facts span{display:block;font-size:15px;line-height:1.45;color:var(--muted);margin-top:12px;max-width:16rem}

/* sections */
.sec{padding:112px 0 0}
.sec-head{display:grid;grid-template-columns:200px minmax(0,1fr);gap:32px;margin-bottom:44px}
.sec-head .label{padding-top:12px}
.sec h2{font:600 40px/1.12 var(--sans);letter-spacing:-.03em;color:var(--ink);margin:0 0 16px;max-width:22ch}
.sec-head>div>p,.teaser .sec-head>p:not(.label){font-size:18px;color:var(--muted);max-width:40rem;margin:0}

.diagram{margin:0;padding:36px 36px 24px;background:var(--surface);border:1px solid var(--line);border-radius:var(--r)}
.diagram figcaption{font:400 13px/1.55 var(--mono);color:var(--faint);margin-top:20px;max-width:52rem}
.dg{display:block;width:100%;height:auto}.dg-tall{display:none;max-width:360px;margin:0 auto}
.dg text{font:500 13.5px var(--mono);fill:var(--text)}
.dg .node rect{fill:var(--paper);stroke:var(--line-strong)}
.dg .node.hot rect{fill:var(--accent-soft);stroke:var(--accent)}.dg .node.hot text{fill:var(--ink)}
.dg .zone{fill:var(--amber-soft);stroke:var(--amber);stroke-dasharray:3 4;stroke-opacity:.6}
.dg .zl{font-size:10.5px;letter-spacing:.14em;fill:var(--amber)}
.dg .lab{font-size:11px;letter-spacing:.12em;fill:var(--faint)}
.dg .edge{stroke:var(--faint);stroke-width:1.4}.dg .edge.hot{stroke:var(--accent);stroke-width:2.4}
.dg .ah{fill:var(--faint)}.dg .ah.hot{fill:var(--accent)}
.dg .sep{stroke:var(--line);stroke-dasharray:2 5}
.dg .say{fill:var(--accent-ink);font-weight:600}.dg .hush{fill:var(--faint);font-size:12px;font-weight:400}
.dg .mask{fill:var(--surface)}
.doc .diagram{margin:28px 0 32px;padding:24px 24px 18px}

.ways{display:grid;grid-template-columns:1fr 1fr;gap:32px}
.way{border-top:1px solid var(--ink);padding-top:18px;min-width:0}.way>p:not(.label){font-size:15px;color:var(--muted);margin:0}
.way .code{margin:14px 0 14px}
.ports{display:grid;grid-template-columns:repeat(4,minmax(0,1fr));gap:32px}
.port{border-top:1px solid var(--ink);padding-top:18px}
.port .num{display:flex;align-items:baseline;gap:10px;margin:18px 0 14px}
.port .num b{font:600 56px/1 var(--sans);letter-spacing:-.04em;color:var(--ink);font-variant-numeric:tabular-nums}
.port .num span{font:500 12px/1.35 var(--mono);color:var(--faint);letter-spacing:.04em;max-width:8rem}
.port h3{font:600 19px/1.3 var(--sans);color:var(--ink);margin:0 0 8px;letter-spacing:-.01em}
.port p{font-size:15px;color:var(--muted);margin:0;line-height:1.55}
.port .why{color:var(--text);margin-bottom:10px}

.ledger{list-style:none;margin:0;padding:0;border-top:1px solid var(--line-strong)}
.ledger li{display:grid;grid-template-columns:64px minmax(0,5fr) minmax(0,7fr);gap:24px;padding:24px 0;border-bottom:1px solid var(--line)}
.ledger .ix{font:500 13px var(--mono);color:var(--amber);padding-top:3px}
.ledger .sit{font-weight:500;color:var(--ink);font-size:17px;line-height:1.5}
.ledger .res{color:var(--muted);font-size:16px;line-height:1.6}

.rt{background:var(--surface);border:1px solid var(--line);border-radius:var(--r);padding:32px 36px 28px}
.rt-legend{display:flex;flex-wrap:wrap;gap:8px 28px;font:500 12px var(--mono);color:var(--muted);margin:0 0 26px}
.rt-legend i{display:inline-block;width:14px;height:8px;margin-right:8px;vertical-align:0}
.sw-hi{background:var(--accent)}.sw-lo{background:var(--amber)}
.rt-row{display:grid;grid-template-columns:230px minmax(0,1fr);gap:24px;align-items:center;padding:12px 0;border-top:1px solid var(--line)}
.rt-row .ph{font-size:15px;color:var(--ink);line-height:1.35}
.bars{display:grid;gap:7px}
.bar{display:flex;align-items:center;gap:10px;font:500 12px var(--mono);color:var(--muted);font-variant-numeric:tabular-nums}
.bar i{display:block;height:9px;border-radius:1px;min-width:2px}
.bar.hi i{background:var(--accent)}.bar.lo i{background:var(--amber)}
.rt-pass{list-style:none;margin:22px 0 0;padding:18px 0 0;border-top:1px solid var(--line);font:400 13px/1.6 var(--mono);color:var(--muted)}
.rt-pass li::before{content:"PASS";color:var(--accent-ink);font-weight:600;margin-right:12px}
.note{font:400 13px/1.55 var(--mono);color:var(--faint);margin:16px 0 0}

.teaser{display:grid;grid-template-columns:minmax(0,5fr) minmax(0,7fr);gap:64px;align-items:start}
.teaser .sec-head{display:block;margin:0}.teaser .label{margin-bottom:16px;padding:0}
.steps{list-style:none;margin:0;padding:0;border-top:1px solid var(--line-strong)}
.steps a{display:grid;grid-template-columns:48px minmax(0,1fr) auto;gap:16px;align-items:baseline;padding:15px 4px;border-bottom:1px solid var(--line);text-decoration:none;color:var(--ink)}
.steps a:hover{background:color-mix(in srgb,var(--accent) 6%,transparent)}
.steps .n{font:500 13px var(--mono);color:var(--faint)}.steps .m{font:500 12px var(--mono);color:var(--faint)}
.steps a:hover .n{color:var(--accent)}

.up{list-style:none;margin:0;padding:0;border-top:1px solid var(--line-strong)}
.up li{display:grid;grid-template-columns:96px minmax(0,1fr) auto;gap:20px;align-items:baseline;padding:18px 0;border-bottom:1px solid var(--line)}
.pill{font:600 11px/1 var(--mono);letter-spacing:.08em;text-transform:uppercase;padding:6px 8px;border-radius:2px;justify-self:start;color:var(--muted);border:1px solid var(--line-strong)}
.pill.merged{background:var(--accent-soft);border-color:transparent;color:var(--accent-ink)}
.up .what{color:var(--ink)}.up .what small{display:block;color:var(--faint);font:400 12px var(--mono);margin-top:2px}
.up .ref{font:500 13px var(--mono)}

.scope{margin-top:112px;border-top:1px solid var(--line);border-bottom:1px solid var(--line);padding:40px 0;display:grid;grid-template-columns:200px minmax(0,1fr);gap:32px}
.scope p{margin:0;max-width:46rem;color:var(--muted)}.scope strong{color:var(--ink)}

/* docs: guides and codelab */
.doc{display:grid;grid-template-columns:288px minmax(0,1fr);max-width:1240px;margin:0 auto}
.rail{position:sticky;top:var(--top);align-self:start;max-height:calc(100vh - var(--top));overflow:auto;padding:40px 24px 48px 32px;border-right:1px solid var(--line)}
.rail .label{margin:0 0 10px}.rail .grp+.grp{margin-top:30px}
.rail ol,.rail ul{list-style:none;margin:0;padding:0}
.rail a{display:grid;grid-template-columns:auto minmax(0,1fr) auto;gap:10px;align-items:baseline;padding:6px 10px;margin:0 -10px;color:var(--muted);text-decoration:none;font-size:15px;line-height:1.4;border-radius:var(--r)}
.rail a:hover{color:var(--ink);background:color-mix(in srgb,var(--ink) 4%,transparent)}
.rail a[aria-current]{color:var(--ink);font-weight:500;background:var(--surface);box-shadow:inset 2px 0 0 var(--accent)}
.rail .n{font:500 12px var(--mono);color:var(--faint);min-width:20px}
.rail .is-done .n{color:var(--accent)}.rail .is-done .n::before{content:"\2713";}.rail .is-done .n span{display:none}
.rail .m{font:500 11px var(--mono);color:var(--faint)}
.rail .tally{font:500 12px var(--mono);color:var(--muted);margin:-2px 0 16px}
.content{padding:56px 64px 120px;min-width:0}
.article{max-width:46rem}
.article h1{font:600 46px/1.08 var(--sans);letter-spacing:-.03em;color:var(--ink);margin:14px 0 22px}
.article h2{font:600 28px/1.2 var(--sans);letter-spacing:-.02em;color:var(--ink);margin:72px 0 16px}
.article h3{font:600 20px/1.3 var(--sans);color:var(--ink);margin:44px 0 12px}
.article h4{font:600 17px var(--sans);color:var(--ink);margin:32px 0 8px}
.article .lede-doc{font-size:19px;line-height:1.6;color:var(--muted);margin:0 0 8px}
.article p,.article ul,.article ol{margin:0 0 18px}.article li{margin:6px 0}.article li>ul,.article li>ol{margin:6px 0 0}
.article strong{color:var(--ink);font-weight:600}
.article img{max-width:100%;height:auto;border-radius:var(--r);border:1px solid var(--line)}
.anchor{margin-left:10px;color:var(--faint);text-decoration:none;opacity:0;font-weight:400;font-size:.8em}
h2:hover .anchor,h3:hover .anchor,.anchor:focus{opacity:1}
blockquote{margin:24px 0;padding:14px 20px;border-left:2px solid var(--accent);background:var(--accent-soft);border-radius:0 var(--r) var(--r) 0;color:var(--text)}
blockquote p:last-child{margin:0}
.table{overflow-x:auto;margin:24px 0 28px;border:1px solid var(--line);border-radius:var(--r);background:var(--surface)}
table{border-collapse:collapse;width:100%;font-size:15px;line-height:1.5}
th,td{text-align:left;vertical-align:top;padding:11px 16px;border-bottom:1px solid var(--line)}
th{font:500 11.5px var(--mono);letter-spacing:.08em;text-transform:uppercase;color:var(--faint);background:var(--paper)}
tr:last-child td{border-bottom:0}
details{margin:18px 0}summary{cursor:pointer;color:var(--ink);font-weight:500}

.code{margin:24px 0 30px;background:var(--term);border:1px solid var(--term-line);border-radius:4px;overflow:hidden;color:var(--term-text)}
.code figcaption{display:flex;align-items:center;gap:12px;min-height:38px;padding:5px 8px 5px 12px;border-bottom:1px solid var(--term-line);font:500 12px var(--mono)}
.code .tag{padding:3px 8px;border-radius:2px;letter-spacing:.07em;text-transform:uppercase;font-size:11px;background:#1b2632;color:var(--term-slate)}
.code .sub{color:var(--term-dim);white-space:nowrap;overflow:hidden;text-overflow:ellipsis}
.code.k-qnx{border-left:2px solid var(--term-teal)}.code.k-qnx .tag{background:rgba(112,229,207,.13);color:var(--term-teal)}
.code.k-error{border-left:2px solid var(--term-amber)}.code.k-error .tag{background:rgba(245,176,65,.13);color:var(--term-amber)}
.code.k-out .tag{background:transparent;padding-left:0;color:var(--term-dim)}
.code pre{margin:0;padding:15px 18px 17px;overflow:auto;font:400 13.5px/1.62 var(--mono)}
.code .c{color:#71879a}.code .p{color:var(--term-teal)}.code .e{color:var(--term-amber)}
.copy{margin-left:auto;font:500 12px var(--mono);color:var(--term-text);background:transparent;border:1px solid var(--term-line);border-radius:var(--r);padding:5px 10px;cursor:pointer}
.copy:hover{border-color:var(--term-dim)}.copy.ok{color:var(--term-teal);border-color:var(--term-teal)}

.toc{display:none}
.toc-inline{margin:0 0 36px;border:1px solid var(--line);border-radius:var(--r);background:var(--surface)}
.toc-inline summary{padding:12px 16px;font:500 12px var(--mono);letter-spacing:.08em;text-transform:uppercase;color:var(--muted)}
.toc-inline ul{list-style:none;margin:0;padding:0 16px 14px}.toc-inline li{margin:4px 0;font-size:15px}
@media (min-width:1280px){.doc.has-toc{grid-template-columns:264px minmax(0,1fr) 224px}.doc.has-toc .rail a{font-size:14.5px}
.toc{display:block;position:sticky;top:var(--top);align-self:start;max-height:calc(100vh - var(--top));overflow:auto;padding:56px 24px 48px 0}
.toc ul{list-style:none;margin:10px 0 0;padding:0;border-left:1px solid var(--line)}
.toc a{display:block;padding:5px 0 5px 14px;margin-left:-1px;border-left:1px solid transparent;font-size:14px;line-height:1.4;color:var(--muted);text-decoration:none}
.toc a:hover{color:var(--ink)}.toc a.on{color:var(--ink);border-left-color:var(--accent)}
.toc-inline{display:none}.content{padding:56px 48px 120px 64px}}

/* codelab */
.step-meta{display:flex;flex-wrap:wrap;gap:8px 24px;font:500 13px var(--mono);color:var(--muted);margin:0 0 12px}
.segs{display:flex;gap:4px;margin:0 0 44px;max-width:28rem}
.segs a{flex:1;height:4px;background:var(--line);border-radius:1px}
.segs a.is-done{background:var(--accent)}.segs a.cur{background:var(--ink)}.segs a.cur.is-done{background:var(--accent-ink)}
.finish{display:flex;flex-wrap:wrap;align-items:center;gap:16px;margin:56px 0 0;padding:24px 0;border-top:1px solid var(--line)}
.done-toggle{display:inline-flex;align-items:center;gap:10px;font:500 15px var(--sans);color:var(--ink);background:var(--surface);border:1px solid var(--line-strong);border-radius:var(--r);padding:11px 16px;cursor:pointer}
.done-toggle i{width:16px;height:16px;border:1.5px solid var(--faint);border-radius:2px;display:inline-grid;place-items:center;font-style:normal;font-size:12px;line-height:1}
.done-toggle[aria-pressed="true"]{border-color:var(--accent);background:var(--accent-soft)}
.done-toggle[aria-pressed="true"] i{background:var(--accent);border-color:var(--accent);color:var(--paper)}
.done-toggle[aria-pressed="true"] i::before{content:"\2713"}
.finish .hint{font:400 12px var(--mono);color:var(--faint)}
.pager{display:grid;grid-template-columns:1fr 1fr;gap:16px;margin-top:8px}
.pager a{display:block;padding:18px 20px;border:1px solid var(--line);border-radius:var(--r);text-decoration:none;background:var(--surface)}
.pager a:hover{border-color:var(--ink)}
.pager small{display:block;font:500 11.5px var(--mono);letter-spacing:.08em;text-transform:uppercase;color:var(--faint);margin-bottom:4px}
.pager span{color:var(--ink);font-weight:500}.pager .next{text-align:right;grid-column:2}
.timeline{list-style:none;margin:40px 0 0;padding:0;border-top:1px solid var(--line-strong)}
.timeline a{display:grid;grid-template-columns:44px minmax(0,1fr) 140px;gap:16px;align-items:center;padding:16px 4px;border-bottom:1px solid var(--line);text-decoration:none;color:var(--ink)}
.timeline a:hover{background:color-mix(in srgb,var(--accent) 6%,transparent)}
.timeline .n{font:500 13px var(--mono);color:var(--faint)}
.timeline .is-done .n{color:var(--accent)}.timeline .is-done .n::before{content:"\2713 "}
.timeline .dur{display:flex;align-items:center;gap:10px;font:500 12px var(--mono);color:var(--faint);justify-content:flex-end}
.timeline .dur i{display:block;height:4px;background:var(--line-strong);border-radius:1px}
.need{display:grid;grid-template-columns:1fr 1fr;gap:16px;margin:32px 0 0}
.need div{background:var(--surface);border:1px solid var(--line);border-radius:var(--r);padding:20px 22px}
.need p:not(.label){margin:8px 0 0;font-size:15.5px;color:var(--text)}
.menu{display:none}

/* evidence */
.ev-head{padding:64px 0 32px;max-width:48rem}
.ev-head h1{font:600 46px/1.08 var(--sans);letter-spacing:-.03em;color:var(--ink);margin:14px 0 18px}
.ev-head p:not(.label){font-size:18px;color:var(--muted);margin:0}
.ev-tools{position:sticky;top:var(--top);z-index:4;background:var(--paper);display:flex;flex-wrap:wrap;gap:10px;align-items:center;padding:14px 0;border-bottom:1px solid var(--line);margin-bottom:8px}
.ev-tools input{font:400 15px var(--sans);color:var(--ink);background:var(--surface);border:1px solid var(--line-strong);border-radius:var(--r);padding:9px 12px;width:260px;max-width:100%}
.chip{font:500 12px var(--mono);color:var(--muted);background:transparent;border:1px solid var(--line);border-radius:999px;padding:6px 11px;cursor:pointer}
.chip:hover{border-color:var(--line-strong);color:var(--ink)}
.chip[aria-pressed="true"]{background:var(--ink);border-color:var(--ink);color:var(--paper)}
.ev-count{margin-left:auto;font:500 12px var(--mono);color:var(--faint)}
.ev-group h2{font:600 22px/1.3 var(--sans);color:var(--ink);margin:44px 0 6px;letter-spacing:-.01em}
.ev-group h2 small{font:500 12px var(--mono);color:var(--faint);margin-left:8px}
.ev-list{list-style:none;margin:0;padding:0}
.ev{display:grid;grid-template-columns:minmax(0,290px) minmax(0,1fr) 84px;gap:20px;align-items:baseline;padding:12px 0;border-bottom:1px solid var(--line)}
.ev a{font:500 13.5px var(--mono);overflow-wrap:anywhere}
.ev .d{font-size:15px;color:var(--muted);line-height:1.5}
.ev .d .pill{margin-right:8px;color:var(--amber);border-color:color-mix(in srgb,var(--amber) 45%,transparent)}
.ev .s{font:400 12px var(--mono);color:var(--faint);text-align:right;font-variant-numeric:tabular-nums}
.ev-empty{padding:48px 0;text-align:center;color:var(--muted)}
.ev-empty button{margin-top:14px}

footer{margin-top:120px;border-top:1px solid var(--line)}
.foot{max-width:1240px;margin:0 auto;padding:40px 32px 56px;display:grid;grid-template-columns:minmax(0,2fr) 1fr 1fr;gap:32px}
.foot p{margin:10px 0 0;font-size:14px;color:var(--muted);max-width:30rem}
.foot ul{list-style:none;margin:10px 0 0;padding:0}.foot li{margin:6px 0}.foot li a{font-size:14px;color:var(--muted);text-decoration:none}
.foot li a:hover{color:var(--ink)}
.doc+footer{margin-top:0}

@media (max-width:1100px){.hero{grid-template-columns:1fr;gap:48px;padding:64px 32px 72px}.ports{grid-template-columns:1fr 1fr;gap:40px 32px}
.facts{grid-template-columns:1fr 1fr}.facts div:nth-child(3){border-left:0;padding-left:0}.facts div:nth-child(n+3){border-top:1px solid var(--line)}
.teaser{grid-template-columns:1fr;gap:32px}}
@media (max-width:900px){.doc,.doc.has-toc{grid-template-columns:1fr}
.rail{position:static;max-height:none;border-right:0;border-bottom:1px solid var(--line);padding:16px;display:none}.rail[data-open]{display:block}
.menu{display:flex;align-items:center;gap:8px;font:500 13px var(--mono);color:var(--ink);background:var(--surface);border:1px solid var(--line-strong);border-radius:var(--r);padding:8px 12px;margin:0 0 28px;cursor:pointer}
.content{padding:24px 16px 88px}.sec-head,.scope{grid-template-columns:1fr;gap:12px}
.top nav a:nth-child(n+4){display:none}}
@media (max-width:640px){.wrap,.hero{padding-left:16px;padding-right:16px}.top-in{padding:0 16px;gap:10px}.brand small{display:none}
.gh{display:none}.theme{margin-left:auto}.top nav{gap:0}.top nav a{padding:6px 7px;font-size:14px}
.hero{padding-top:40px;padding-bottom:48px}.lede{font-size:18px}.term-body{height:400px;font-size:12px;padding:14px}
.term-bar .where{display:none}
.facts{grid-template-columns:1fr}.facts div,.facts div:nth-child(3){border-left:0;padding:24px 0;border-top:1px solid var(--line)}.facts div:first-child{border-top:0}
.facts b{font-size:44px}.sec{padding-top:80px}.sec h2{font-size:31px}.ports,.ways{grid-template-columns:1fr}
.diagram{padding:20px 12px 16px}.dg-wide{display:none}.dg-tall{display:block}
.ledger li{grid-template-columns:40px minmax(0,1fr);gap:6px 12px}.ledger .res{grid-column:2}
.rt{padding:22px 18px}.rt-row{grid-template-columns:1fr;gap:10px}
.up li{grid-template-columns:1fr;gap:8px}.article h1,.ev-head h1{font-size:34px}.article h2{font-size:24px;margin-top:56px}
.pager{grid-template-columns:1fr}.pager .next{grid-column:1}.need{grid-template-columns:1fr}
.timeline a{grid-template-columns:36px minmax(0,1fr) auto}.timeline .dur i{display:none}
.ev{grid-template-columns:1fr;gap:4px}.ev .s{text-align:left}.ev-tools input{width:100%}.ev-count{margin-left:0}
.foot{grid-template-columns:1fr 1fr;padding:32px 16px 48px}.foot>div:first-child{grid-column:1/-1}.scope{margin-top:80px}}
@media (prefers-reduced-motion:no-preference){a,.btn,.chip,.rail a,.steps a,.timeline a,.pager a,.done-toggle{transition:color .15s ease-out,background-color .15s ease-out,border-color .15s ease-out}}
'''

JS = r'''
(function(){
var store={get:function(k){try{return JSON.parse(localStorage.getItem(k)||'null')}catch(e){return null}},
set:function(k,v){try{localStorage.setItem(k,JSON.stringify(v))}catch(e){}}};

document.querySelectorAll('figure.code[data-copy]').forEach(function(f){
  if(!navigator.clipboard)return;
  var b=document.createElement('button');b.type='button';b.className='copy';b.textContent='Copy';
  b.setAttribute('aria-label','Copy this code');
  b.addEventListener('click',function(){navigator.clipboard.writeText(f.querySelector('code').innerText).then(function(){
    b.textContent='Copied';b.classList.add('ok');setTimeout(function(){b.textContent='Copy';b.classList.remove('ok')},1600)})});
  f.querySelector('figcaption').appendChild(b)});

var th=document.querySelector('.theme');
if(th)th.addEventListener('click',function(){var d=document.documentElement,dark=d.getAttribute('data-theme')!=='dark';
  if(dark)d.setAttribute('data-theme','dark');else d.removeAttribute('data-theme');th.setAttribute('aria-pressed',String(dark));
  try{localStorage.setItem('qfuse-theme',dark?'dark':'light')}catch(e){}});
if(th)th.setAttribute('aria-pressed',String(document.documentElement.getAttribute('data-theme')==='dark'));

var menu=document.querySelector('.menu'),rail=document.querySelector('.rail');
if(menu&&rail)menu.addEventListener('click',function(){var o=rail.toggleAttribute('data-open');menu.setAttribute('aria-expanded',String(o))});

document.addEventListener('keydown',function(e){
  if(e.altKey||e.metaKey||e.ctrlKey||e.shiftKey||(e.target.closest&&e.target.closest('input,textarea,select,button,[contenteditable]')))return;
  var a=document.querySelector(e.key==='ArrowRight'?'.pager .next':e.key==='ArrowLeft'?'.pager .prev':null);if(a)location.href=a.href});

/* codelab progress, kept in this browser only */
var KEY='qfuse-codelab-done';
function done(){var d=store.get(KEY);return Array.isArray(d)?d:[]}
function paint(){
  var d=done();
  document.querySelectorAll('[data-step]').forEach(function(el){el.classList.toggle('is-done',d.indexOf(el.getAttribute('data-step'))>=0)});
  document.querySelectorAll('[data-tally]').forEach(function(el){
    var n=document.querySelectorAll('.rail [data-step]').length,k=0;
    document.querySelectorAll('.rail [data-step]').forEach(function(s){if(d.indexOf(s.getAttribute('data-step'))>=0)k++});
    el.textContent=k+' of '+n+' steps done'});
  var t=document.querySelector('.done-toggle');
  if(t){var on=d.indexOf(t.getAttribute('data-toggle'))>=0;t.setAttribute('aria-pressed',String(on));
    t.querySelector('span').textContent=on?'Step complete':'Mark this step complete'}
  var c=document.querySelector('[data-continue]');
  if(c&&d.length){var rows=[].slice.call(document.querySelectorAll('.timeline [data-step]'));
    var next=rows.filter(function(s){return d.indexOf(s.getAttribute('data-step'))<0})[0];
    c.querySelector('span').textContent=next?'Continue at step '+next.getAttribute('data-n'):'All steps done: review';
    if(next)c.href=next.getAttribute('href')}}
var tog=document.querySelector('.done-toggle');
if(tog)tog.addEventListener('click',function(){var d=done(),s=tog.getAttribute('data-toggle'),i=d.indexOf(s);
  if(i>=0)d.splice(i,1);else d.push(s);store.set(KEY,d);paint()});
paint();

/* on-page contents: mark the section being read */
var toc=document.querySelectorAll('.toc a');
if(toc.length&&'IntersectionObserver'in window){
  var map={};toc.forEach(function(a){map[a.getAttribute('href').slice(1)]=a});
  var io=new IntersectionObserver(function(es){es.forEach(function(e){if(e.isIntersecting){
    toc.forEach(function(a){a.classList.remove('on')});var a=map[e.target.id];if(a)a.classList.add('on')}})},{rootMargin:'-80px 0px -70% 0px'});
  Object.keys(map).forEach(function(id){var h=document.getElementById(id);if(h)io.observe(h)})}

/* terminal replay of the recorded demo */
var term=document.querySelector('.term');
if(term){
  var body=term.querySelector('.term-body'),data=JSON.parse(document.getElementById('demo-data').textContent),run=0;
  var reduce=window.matchMedia&&matchMedia('(prefers-reduced-motion: reduce)').matches;
  function line(it){var d=document.createElement('div');
    if(it[0]==='ch'){d.className='ln ch';d.textContent=it[1];return d}
    if(it[0]==='out'){d.className='ln out'+(it[2]?' '+it[2]:'');d.textContent=it[1];return d}
    d.className='ln cmd w-'+it[1].toLowerCase()+(it[3]?' '+it[3]:'');
    var p=document.createElement('span');p.className='p';p.textContent=it[1]+' $ ';
    var t=document.createElement('span');t.className='t';t.textContent=it[2];d.appendChild(p);d.appendChild(t);return d}
  function wait(ms,id){return new Promise(function(ok,no){setTimeout(function(){id===run?ok():no()},ms)})}
  function bottom(){body.scrollTop=body.scrollHeight}
  function all(){run++;body.textContent='';data.forEach(function(it){body.appendChild(line(it))});term.classList.remove('playing');bottom()}
  async function play(){var id=++run;body.textContent='';term.classList.add('playing');
    try{for(var k=0;k<data.length;k++){var it=data[k];
      if(it[0]==='cmd'){var d=line(it),t=d.querySelector('.t'),s=it[2],c=document.createElement('span');c.className='caret';
        t.textContent='';d.appendChild(c);body.appendChild(d);bottom();await wait(260,id);
        var step=Math.max(1,Math.ceil(s.length/40));
        for(var i=0;i<s.length;i+=step){t.textContent=s.slice(0,i+step);await wait(18,id)}
        await wait(340,id);c.remove()}
      else{body.appendChild(line(it));bottom();await wait(it[0]==='ch'?520:75,id)}}
      term.classList.remove('playing')}catch(e){}}
  var seen=null;function stop(){if(seen){seen.disconnect();seen=null}}
  term.querySelector('[data-act=replay]').addEventListener('click',function(){stop();play()});
  term.querySelector('[data-act=skip]').addEventListener('click',function(){stop();all()});
  if(!reduce&&'IntersectionObserver'in window){
    seen=new IntersectionObserver(function(es){if(es[0].isIntersecting){stop();play()}},{threshold:.35});seen.observe(term)}}

/* evidence filter */
var q=document.getElementById('ev-q');
if(q){var group='all',chips=document.querySelectorAll('.chip');
  function filter(){var s=q.value.toLowerCase().trim(),n=0;
    document.querySelectorAll('.ev-group').forEach(function(g){var k=0;
      g.querySelectorAll('.ev').forEach(function(r){var ok=(group==='all'||r.getAttribute('data-g')===group||(group==='before'&&r.hasAttribute('data-before')))
        &&(!s||r.getAttribute('data-text').indexOf(s)>=0);r.hidden=!ok;if(ok)k++});g.hidden=!k;n+=k});
    document.querySelector('[data-count]').textContent=n+(n===1?' file':' files');
    document.querySelector('.ev-empty').hidden=n>0}
  q.addEventListener('input',filter);
  chips.forEach(function(c){c.addEventListener('click',function(){group=c.getAttribute('data-g');
    chips.forEach(function(x){x.setAttribute('aria-pressed',String(x===c))});filter()})});
  document.querySelector('.ev-empty button').addEventListener('click',function(){q.value='';chips[0].click()});
  filter()}
})();
'''

THEME_BUTTON = ('<button class="theme" type="button" aria-label="Dark theme" aria-pressed="false" title="Switch light or dark">'
                '<svg class="sun" viewBox="0 0 16 16" aria-hidden="true"><circle cx="8" cy="8" r="3"/><path d="M8 1v1.5M8 13.5V15M1 8h1.5M13.5 8H15M3 3l1 1M12 12l1 1M3 13l1-1M12 4l1-1"/></svg>'
                '<svg class="moon" viewBox="0 0 16 16" aria-hidden="true"><path d="M13.5 10A6 6 0 0 1 6 2.5a6 6 0 1 0 7.5 7.5z"/></svg></button>')

GITHUB_ICON = ('<svg viewBox="0 0 16 16" aria-hidden="true"><path d="M8 0C3.58 0 0 3.58 0 8c0 3.54 2.29 6.53 5.47 7.59.4.07.55-.17.55-.38 '
               '0-.19-.01-.82-.01-1.49-2.01.37-2.53-.49-2.69-.94-.09-.23-.48-.94-.82-1.13-.28-.15-.68-.52-.01-.53.63-.01 1.08.58 '
               '1.23.82.72 1.21 1.87.87 2.33.66.07-.52.28-.87.51-1.07-1.78-.2-3.64-.89-3.64-3.95 0-.87.31-1.59.82-2.15-.08-.2-.36-1.02.08-2.12 '
               '0 0 .67-.21 2.2.82.64-.18 1.32-.27 2-.27.68 0 1.36.09 2 .27 1.53-1.04 2.2-.82 2.2-.82.44 1.1.16 1.92.08 2.12.51.56.82 1.27.82 '
               '2.15 0 3.07-1.87 3.75-3.65 3.95.29.25.54.73.54 1.48 0 1.07-.01 1.93-.01 2.2 0 .21.15.46.55.38A8.013 8.013 0 0016 8c0-4.42-3.58-8-8-8z"/></svg>')


def page(title, body, depth, current='', description=''):
    up = '../' * depth
    nav = [('codelab/index.html', 'Codelab', 'codelab'), ('guide/usage.html', 'Guides', 'guide'),
           ('proof/index.html', 'Evidence', 'proof')]
    links = ''.join('<a href="%s%s"%s>%s</a>' % (up, href, ' aria-current="page"' if key == current else '', label)
                    for href, label, key in nav)
    foot_learn = ''.join('<li><a href="%s%s">%s</a></li>' % (up, h, t) for h, t in [
        ('codelab/index.html', 'Codelab'), ('guide/usage.html', 'Usage'), ('guide/porting.html', 'Porting'),
        ('guide/profile.html', 'Supported profile'), ('guide/architecture.html', 'Architecture')])
    foot_check = ''.join('<li><a href="%s">%s</a></li>' % (h if h.startswith('http') else up + h, t) for h, t in [
        ('guide/verification.html', 'Verification'), ('proof/index.html', 'Recorded runs'),
        ('guide/reproduce.html', 'Reproduce'), ('guide/ai-workflow.html', 'How it was built'), (REPO, 'GitHub')])
    return f'''<!doctype html>
<html lang="en"><head><meta charset="utf-8"><meta name="viewport" content="width=device-width,initial-scale=1">
<title>{html.escape(title)}</title><meta name="description" content="{html.escape(description)}">
<meta name="color-scheme" content="light"><meta name="theme-color" content="#f6f7f5">
<script>try{{if(localStorage.getItem('qfuse-theme')==='dark')document.documentElement.setAttribute('data-theme','dark')}}catch(e){{}}</script>
<link rel="icon" href="{up}assets/qfuse-mark.svg">{FONTS}<link rel="stylesheet" href="{up}site.css">
<meta property="og:title" content="{html.escape(title)}"><meta property="og:description" content="{html.escape(description)}">
<meta property="og:image" content="{up}assets/qfuse-social.png"><meta name="twitter:card" content="summary_large_image">
</head><body>
<a class="skip" href="#main">Skip to content</a>
<header class="top"><div class="top-in"><a class="brand" href="{up}index.html" aria-label="QFuse home"><img src="{up}assets/qfuse-mark.svg" alt="">
<b>QFuse</b><small>for QNX 8.0</small></a><nav aria-label="Site">{links}</nav>
<a class="gh" href="{REPO}">{GITHUB_ICON}<span>gowtham0992/qfuse</span></a>{THEME_BUTTON}</div></header>
{body}
<footer><div class="foot"><div><a class="brand" href="{up}index.html"><img src="{up}assets/qfuse-mark.svg" alt=""><b>QFuse</b></a>
<p>Linux FUSE filesystems as native QNX 8.0 resource managers. QFuse's code is MIT; the built library also contains LGPL-2.1 parts of libfuse. Every number on this site is read from a recorded run in the repository when the site is built.</p></div>
<div><p class="label">Learn</p><ul>{foot_learn}</ul></div><div><p class="label">Check</p><ul>{foot_check}</ul></div></div></footer>
<script src="{up}site.js"></script></body></html>
'''


# ------------------------------------------------------------------ source --

def readme_rows(readme, first_header):
    """Rows of the README table whose header starts with FIRST_HEADER."""
    m = re.search(r'^\| %s \|.*?\n(?:\|.*\n?)+' % re.escape(first_header), readme, re.M)
    if not m:
        raise SystemExit('README table not found: ' + first_header)
    rows = []
    for line in m.group(0).strip().split('\n')[2:]:
        rows.append([c.strip() for c in re.split(r'(?<!\\)\|', line.strip().strip('|'))])
    return rows


def demo_transcript():
    """The narrated demo's recorded transcript: chapters, commands and output,
    up to the real-time table, which the page shows as a chart instead."""
    text = (PROOF / 'demo-current.txt').read_text()
    date = re.search(r'(\d{4}-\d{2}-\d{2}) UTC\. (QNX [\d.]+ \w+)', text)
    items, chapters, realtime = [], 0, []
    section = None
    for raw in text.split('\n'):
        line = raw.rstrip()
        ch = re.match(r'^=== (.*) ===$', line)
        if ch:
            section = ch.group(1)
            if 'priority' in section:
                continue
            chapters += 1
            items.append(['ch', section])
            continue
        if section is None or not line.strip():
            continue
        if 'priority' in section:
            realtime.append(line)
            continue
        cmd = re.match(r'^(Mac|laptop|QNX) \$ (.*)$', line)
        if cmd:
            body = re.sub(r'\s*#.*$', '', cmd.group(2)) if cmd.group(2).startswith('devb') else cmd.group(2)
            fault = 'fault' if re.search(r'KILL|pause the', body) else ''
            items.append(['cmd', cmd.group(1), body, fault])
        elif items and items[-1][0] == 'cmd' and items[-1][2].endswith('\\'):
            items[-1][2] += '\n    ' + line.strip()
        else:
            cls = ('ok' if re.search(r'ready \(pid|appears to be OK|restarted 1 time|restored', line) else
                   'fault' if re.search(r'gave up|cancelled waits: 1|timed out|ETIMEDOUT', line) else '')
            items.append(['out', line, cls])
    return items, (date.group(1), date.group(2)) if date else ('', ''), realtime


def terminal_html(items, when):
    def line(it):
        if it[0] == 'ch':
            return '<div class="ln ch">%s</div>' % html.escape(it[1])
        if it[0] == 'out':
            return '<div class="ln out%s">%s</div>' % (' ' + it[2] if it[2] else '', html.escape(it[1]))
        return '<div class="ln cmd w-%s%s"><span class="p">%s $ </span><span class="t">%s</span></div>' % (
            it[1].lower(), ' ' + it[3] if it[3] else '', it[1], html.escape(it[2]))
    data = json.dumps(items).replace('</', '<\\/')
    return f'''<div><div class="term" aria-label="Recorded QNX demo transcript">
<div class="term-bar"><span class="live" aria-hidden="true"></span><span class="where">{html.escape(when[1])} guest · QEMU · recorded {when[0]}</span>
<span class="ctl"><button type="button" data-act="replay">Replay</button><button type="button" data-act="skip">Show all</button></span></div>
<div class="term-body" tabindex="0" role="log" aria-label="Transcript">{''.join(line(it) for it in items)}</div></div>
<p class="term-cap">Real output, replayed from <a href="proof/demo-current.txt">demo-current.txt</a>, not a mock-up.
A volume formatted on macOS, served by a FUSE driver on QNX, killed, and back in seconds.</p>
<script type="application/json" id="demo-data">{data}</script></div>'''


# ------------------------------------------------------------------- pages --

def doc(rail, content, toc=''):
    menu = '<button class="menu" type="button" aria-expanded="false">&#9776; Contents</button>'
    return '<div class="doc%s">%s<main id="main" class="content">%s<div class="article">%s</div></main>%s</div>' % (
        ' has-toc' if toc else '', rail, menu, content, toc)


def build_codelab():
    text = (GUIDE / 'codelab.md').read_text()
    title_line, _, rest = text.partition('\n')
    title = title_line.lstrip('# ').replace('Codelab: ', '')
    title = title[0].upper() + title[1:]
    sections = re.split(r'^## ', rest, flags=re.M)
    intro, steps = sections[0], []
    for s in sections[1:]:
        head, _, body = s.partition('\n')
        m = re.match(r'(\d+)\.\s+(.*?)\s*(?:\((\d+)\s*min\))?$', head.strip())
        if m:
            steps.append({'n': m.group(1), 'title': m.group(2), 'min': int(m.group(3) or 0), 'body': body, 'head': head})
        else:
            steps.append({'n': '', 'title': head.strip(), 'min': 0, 'body': body, 'head': head})
    for i, s in enumerate(steps):
        s['file'] = ('%02d-%s' % (i + 1, slug(s['title'])))[:60].rstrip('-')
    anchors = {slug(s['head']): s['file'] for s in steps}
    numbered = [s for s in steps if s['n']]
    after = [s for s in steps if not s['n']]
    total = sum(s['min'] for s in numbered)
    plain = lambda t: inline(t, lambda x: x)

    def rail(current):
        def item(s):
            mark = ' data-step="%s"' % s['file'] if s['n'] else ''
            return '<li><a href="%s.html"%s%s><span class="n"><span>%s</span></span><span>%s</span>%s</a></li>' % (
                s['file'], mark, ' aria-current="step"' if current is s else '', ('%02d' % int(s['n'])) if s['n'] else '&middot;',
                plain(s['title']), '<span class="m">%d min</span>' % s['min'] if s['min'] else '')
        over = '<li><a href="index.html"%s><span class="n"><span>&#9656;</span></span><span>Overview</span></a></li>' % (
            ' aria-current="page"' if current is None else '')
        return ('<aside class="rail" aria-label="Codelab steps"><div class="grp"><p class="label">Codelab · %d min</p>'
                '<p class="tally" data-tally>0 of %d steps done</p><ol>%s%s</ol></div>'
                '<div class="grp"><p class="label">After the codelab</p><ul>%s</ul></div>'
                '<div class="grp"><p class="label">Next</p><ul><li><a href="../guide/porting.html"><span class="n"><span>&rarr;</span></span>'
                '<span>Porting guide</span></a></li><li><a href="../guide/profile.html"><span class="n"><span>&rarr;</span></span>'
                '<span>Supported profile</span></a></li></ul></div></aside>') % (
            total, len(numbered), over, ''.join(item(s) for s in numbered), ''.join(item(s) for s in after))

    links = Links(1, anchors)
    # The intro: "You will ..." as the lede, then time and requirements as two cards.
    paras = [p.strip() for p in intro.strip().split('\n\n')]
    lede = inline(' '.join(paras[0].split()).replace('**You will** ', 'You will '), links)
    req = ' '.join(paras[1].split())
    time_m = re.match(r'\*\*Time:\*\*\s*(.*?)\s*\*\*You need:\*\*\s*(.*)$', req)
    need = ('<div class="need"><div><p class="label">Time</p><p>%s</p></div><div><p class="label">You need</p><p>%s</p></div></div>' % (
        inline(time_m.group(1), links), inline(time_m.group(2), links))) if time_m else markdown(paras[1], links)[0]
    rest_intro = markdown('\n\n'.join(paras[2:]), links)[0]
    longest = max(s['min'] for s in numbered)
    timeline = ''.join(
        '<li><a href="%s.html" data-step="%s" data-n="%s"><span class="n">%02d</span><span>%s</span>'
        '<span class="dur"><i style="width:%dpx"></i>%d min</span></a></li>' % (
            s['file'], s['file'], s['n'], int(s['n']), plain(s['title']), round(64 * s['min'] / longest), s['min'])
        for s in numbered)
    overview = ('<p class="label">Codelab · <b>%d steps</b> · %d minutes</p><h1>%s</h1><p class="lede-doc">%s</p>%s'
                '<div class="cta"><a class="btn primary" href="%s.html" data-continue><span>Start with step 1</span>'
                '<span class="arr">&rarr;</span></a><a class="btn" href="../guide/porting.html">Read the porting guide</a></div>'
                '%s<ol class="timeline">%s</ol>') % (
        len(numbered), total, html.escape(title), lede, need, numbered[0]['file'], rest_intro, timeline)
    write('codelab/index.html', page('Codelab · QFuse', doc(rail(None), overview), 1, 'codelab',
                                     'Bring a Linux FUSE filesystem to QNX 8.0, step by step: the exFAT driver in %d minutes.' % total))
    for i, s in enumerate(steps):
        content, _ = markdown(s['body'], links)
        prev = steps[i - 1] if i else None
        nxt = steps[i + 1] if i + 1 < len(steps) else None
        pager = '<nav class="pager" aria-label="Previous and next">'
        pager += ('<a class="prev" href="%s.html"><small>&larr; Previous</small><span>%s</span></a>' % (prev['file'], plain(prev['title']))
                  if prev else '<a class="prev" href="index.html"><small>&larr; Back</small><span>Overview</span></a>')
        pager += ('<a class="next" href="%s.html"><small>Next &rarr;</small><span>%s</span></a>' % (nxt['file'], plain(nxt['title']))
                  if nxt else '<a class="next" href="../guide/porting.html"><small>Next &rarr;</small><span>Port your own filesystem</span></a>')
        pager += '</nav>'
        if s['n']:
            k = numbered.index(s)
            left = sum(x['min'] for x in numbered[k:])
            head = ('<p class="label">Codelab · <b>Step %s of %d</b></p><h1>%s</h1>'
                    '<div class="step-meta"><span>%d min</span><span>about %d min left, this step included</span></div>'
                    '<div class="segs" aria-hidden="true">%s</div>') % (
                s['n'], len(numbered), plain(s['title']), s['min'], left,
                ''.join('<a href="%s.html" data-step="%s" tabindex="-1"%s></a>' % (
                    x['file'], x['file'], ' class="cur"' if x is s else '') for x in numbered))
            finish = ('<div class="finish"><button class="done-toggle" type="button" data-toggle="%s" aria-pressed="false"><i aria-hidden="true"></i>'
                      '<span>Mark this step complete</span></button><span class="hint">Saved in this browser only · &larr; &rarr; keys move between steps</span></div>') % s['file']
        else:
            head = '<p class="label">After the codelab</p><h1>%s</h1>' % plain(s['title'])
            finish = '<div class="finish"></div>'
        write('codelab/%s.html' % s['file'], page('%s · QFuse codelab' % re.sub(r'`', '', s['title']),
                                                 doc(rail(s), head + content + finish + pager), 1, 'codelab',
                                                 'QFuse codelab: ' + re.sub(r'`', '', s['title'])))
    return steps


GUIDE_GROUPS = [('Start here', ['codelab', 'usage', 'build']),
                ('Port and understand', ['porting', 'profile', 'architecture']),
                ('Evidence', ['verification', 'measurement', 'security', 'live-workflow', 'reproduce']),
                ('Context', ['background', 'ai-workflow'])]


def build_guides(steps):
    anchors = {slug(s['head']): s['file'] for s in steps}
    names = dict(GUIDES)
    for name, short in GUIDES:
        if name == 'codelab':
            continue
        source = (GUIDE / (name + '.md')).read_text()
        title_line, _, rest = source.partition('\n')
        title = title_line.lstrip('# ').strip()
        links = Links(1, anchors)
        body, headings = markdown(rest, links)
        h2 = [(text, hid) for level, text, hid in headings if level == 2]
        items = ''.join('<li><a href="#%s">%s</a></li>' % (hid, inline(text, lambda t: t)) for text, hid in h2)
        groups = ''.join('<div class="grp"><p class="label">%s</p><ul>%s</ul></div>' % (g, ''.join(
            '<li><a href="%s"%s><span>%s</span></a></li>' % ('../codelab/index.html' if n == 'codelab' else n + '.html',
                                                            ' aria-current="page"' if n == name else '', names[n]) for n in ns))
            for g, ns in GUIDE_GROUPS)
        rail = '<aside class="rail" aria-label="Guides">%s</aside>' % groups
        toc = ('<aside class="toc" aria-label="On this page"><p class="label">On this page</p><ul>%s</ul></aside>' % items) if len(h2) > 2 else ''
        inline_toc = ('<details class="toc-inline"><summary>On this page</summary><ul>%s</ul></details>' % items) if toc else ''
        group = next(g for g, ns in GUIDE_GROUPS if name in ns)
        content = '<p class="label">Guide · <b>%s</b></p><h1>%s</h1>%s%s' % (group, inline(title, links), inline_toc, body)
        write('guide/%s.html' % name, page('%s · QFuse' % title, doc(rail, content, toc), 1, 'guide', title))


PROOF_GROUPS = [
    ('exfat', 'exFAT', r'exfat'),
    ('s3fs', 's3fs', r's3fs'),
    ('bindfs', 'bindfs', r'bindfs'),
    ('sshfs', 'SSHFS and the live workflow', r'sshfs|^live-|^demo'),
    ('timing', 'Priority, deadlines and stalls', r'deadline|priority|realtime|smp|stall|cancel'),
    ('life', 'Lifecycle, close and namespace', r'close|restart|release|namespace|management|limits|bounded|interrupt'),
    ('measure', 'Measurement and caching', r'measurement|^stat-|profile|directory|attribute|random'),
    ('native', 'Native mounts and the FUSE contract', r'native-|improved-|fuse-contract|review|new-gates|case-variant|linux'),
    ('build', 'Builds and reproduction', r'build|clone|recipe|sdk|reproduction|upstream|source'),
]


def build_proofs():
    (OUT / 'proof').mkdir(parents=True, exist_ok=True)
    groups = {key: [] for key, _, _ in PROOF_GROUPS}
    groups['other'] = []
    before = 0
    for path in sorted(PROOF.iterdir()):
        if not path.is_file() or path.suffix not in ('.txt', '.json', '.tsv', '.cast'):
            continue
        shutil.copyfile(path, OUT / 'proof' / path.name)
        first = ''
        if path.suffix == '.txt':
            first = next((l.strip() for l in path.read_text(errors='replace').splitlines() if l.strip()), '')
        elif path.suffix == '.json':
            first = 'Machine-readable record (JSON)'
        key = next((k for k, _, rx in PROOF_GROUPS if re.search(rx, path.stem)), 'other')
        is_before = 'before' in path.stem
        before += is_before
        size = path.stat().st_size
        groups[key].append('<li class="ev" data-g="%s"%s data-text="%s"><a href="%s">%s</a><span class="d">%s%s</span><span class="s">%s</span></li>' % (
            key, ' data-before' if is_before else '', html.escape((path.name + ' ' + first).lower()), html.escape(path.name),
            html.escape(path.name), '<span class="pill">before the fix</span>' if is_before else '', html.escape(first[:180]),
            ('%.1f KB' % (size / 1024)) if size >= 1024 else '%d B' % size))
    count = sum(len(v) for v in groups.values())
    titles = dict((k, t) for k, t, _ in PROOF_GROUPS)
    titles['other'] = 'Other'
    order = [k for k, _, _ in PROOF_GROUPS] + ['other']
    chips = '<button class="chip" type="button" data-g="all" aria-pressed="true">All</button>'
    chips += '<button class="chip" type="button" data-g="before" aria-pressed="false">Failing runs kept (%d)</button>' % before
    chips += ''.join('<button class="chip" type="button" data-g="%s" aria-pressed="false">%s</button>' % (k, html.escape(titles[k].split(' and ')[0].split(',')[0]))
                     for k in order if groups[k])
    sections = ''.join('<section class="ev-group"><h2>%s<small>%d</small></h2><ul class="ev-list">%s</ul></section>' % (
        html.escape(titles[k]), len(groups[k]), ''.join(groups[k])) for k in order if groups[k])
    body = f'''<main id="main" class="wrap"><div class="ev-head"><p class="label">Evidence · <b>{count} files</b></p>
<h1>Recorded test runs</h1><p>Every claim in the guides points to one of these files: a run's output, kept exactly as it was printed.
{before} of them are runs on an earlier build that failed, kept beside the fix they led to. Most are from the QNX 8.0 guests; Linux reference
runs and build records say so in their first line.</p></div>
<div class="ev-tools" role="search"><label class="label" for="ev-q" style="position:absolute;left:-999px">Filter recorded runs</label>
<input id="ev-q" type="search" placeholder="Filter by name or content" autocomplete="off">{chips}<span class="ev-count" data-count aria-live="polite">{count} files</span></div>
{sections}<div class="ev-empty" hidden><p>No recorded run matches that filter.</p><button class="btn" type="button">Clear the filter</button></div></main>'''
    write('proof/index.html', page('Recorded test runs · QFuse', body, 1, 'proof',
                                   'Every recorded QNX test run behind the QFuse guides, including the failing runs before each fix.'))
    return count


def build_home(proof_count, steps):
    readme = (ROOT / 'README.md').read_text()
    links = Links(0)
    items, when, realtime = demo_transcript()

    ported = readme_rows(readme, 'You want to')
    cards = []
    for want, fs, change in ported:
        m = re.match(r'(\d+) lines', change) or re.search(r'none to its FUSE code; (\d+) added lines', change)
        lines = m.group(1) if m else '0'
        name = re.sub(r'\[([^\]]+)\]\([^)]+\)', r'\1', fs)
        cards.append('<article class="port"><p class="label">%s</p><div class="num"><b>%s</b><span>lines added to its source</span></div>'
                     '<h3>%s</h3><p class="why">%s</p><p>%s</p></article>' % (
                         html.escape(name), lines, html.escape(re.sub(r'\s[\d.]+$', '', name)),
                         inline(want, links), inline(change[0].upper() + change[1:], links)))

    faults = readme_rows(readme, 'Situation')
    ledger = ''.join('<li><span class="ix">F%d</span><span class="sit">%s</span><span class="res">%s</span></li>' % (
        n + 1, inline(a, links), inline(b, links)) for n, (a, b) in enumerate(faults))

    rows = []
    for line in realtime:
        m = re.match(r'^INFO (.+?)\s{2,}(\d+)\s+(\d+)\s+(\d+) \|\s+(\d+)$', line)
        # Only the phases in which QFuse is doing something are charted.
        if m and m.group(1) != 'phase' and m.group(1) not in ('no filesystem activity', 'filesystem killed'):
            rows.append((m.group(1), int(m.group(2)), int(m.group(5))))
    turns = next((l[5:] for l in realtime if 'turns completed' in l), '')
    late = next((l[5:] for l in realtime if 'more than 1 ms late' in l), '')
    passes = [l[5:] for l in realtime if l.startswith('PASS ')]
    top = max(max(a, b) for _, a, b in rows) * 1.08 if rows else 1
    chart = ''.join(
        '<div class="rt-row"><span class="ph">%s</span><div class="bars">'
        '<span class="bar hi"><i style="width:%.1f%%"></i>%d µs</span><span class="bar lo"><i style="width:%.1f%%"></i>%d µs</span></div></div>' % (
            html.escape(ph[0].upper() + ph[1:]), 100 * a / top * .82, a, 100 * b / top * .82, b) for ph, a, b in rows)

    up_rows = readme_rows(readme, 'Change')
    upstream = ''.join('<li><span class="pill%s">%s</span><span class="what">%s<small>%s</small></span><span class="ref">%s</span></li>' % (
        ' merged' if 'merged' in state else '', 'merged' if 'merged' in state else 'open',
        inline(change, links), html.escape(re.sub(r'\*\*', '', state)), inline(pr, links)) for change, pr, state in up_rows)
    merged = sum('merged' in r[2] for r in up_rows)

    campaign = (PROOF / 'exfat-campaign.txt').read_text()
    kills = re.search(r'--kills (\d+)', campaign).group(1)
    regress = re.search(r'full native regression, [^:]+: (\d+) PASS, 0 FAIL on each', readme).group(1)

    numbered = [s for s in steps if s['n']]
    total = sum(s['min'] for s in numbered)
    step_list = ''.join('<li><a href="codelab/%s.html"><span class="n">%02d</span><span>%s</span><span class="m">%d min</span></a></li>' % (
        s['file'], int(s['n']), inline(s['title'], lambda t: t), s['min']) for s in numbered)

    build_cmds = ('source "$QNX_SDP_ROOT/qnxsdp-env.sh"\nexport QFUSE_ARCH=x86_64      # or aarch64le\n'
                  'make install-sshfs            # library, tools and SSHFS')
    apk_cmds = '# once QNX publishes them (submitted)\napk add qfuse sshfs     # + qfuse-dev to build\nsshfs user@host:/dir /mnt/dir -f'
    body = f'''<main id="main">
<div class="band"><section class="hero">
<div><p class="label">Open-source port · <b>libfuse3 for QNX 8.0</b></p>
<h1 class="display">Linux filesystems, <em>native on&nbsp;QNX.</em></h1>
<p class="lede">QFuse is a <code>libfuse3</code> for QNX 8.0. A filesystem written for Linux's FUSE&nbsp;3 API compiles against it
and mounts as an ordinary QNX path, served by its own process. Kill that process and the system carries on; QFuse checks the volume and brings it back.</p>
<div class="cta"><a class="btn primary" href="codelab/index.html">Start the codelab <small>{total} min</small><span class="arr">&rarr;</span></a>
<a class="btn" href="https://youtu.be/YEc3trXMxLY">Watch the demo <small>3 min</small></a>
<a class="btn" href="{REPO}">Source on GitHub</a></div>
<ul class="specs"><li>v0.9.3</li><li>x86_64 and aarch64le</li><li>FUSE 3 high-level API</li><li>verified in QEMU</li><li>MIT, with LGPL-2.1 libfuse parts</li></ul></div>
{terminal_html(items, when)}
</section></div>

<div class="wrap">
<div class="facts"><div><b>{len(ported)}</b><span>filesystems ported and tested: exFAT, SSHFS, bindfs and s3fs</span></div>
<div><b>{merged}</b><span>porting changes merged by upstream maintainers</span></div>
<div><b>{kills}</b><span>random kills per guest of the exFAT driver with its crash-order patch; none left a volume its checker could not repair</span></div>
<div><b>{regress}</b><span>regression checks, all passing on each of the two guests in the latest full run</span></div></div>

<section class="sec"><div class="sec-head"><p class="label">01 · How it works</p><div>
<h2>A microkernel never needed the kernel module.</h2>
<p>On Linux, FUSE exists to carry file requests out of the kernel to a user process. On QNX every filesystem already is a user
process that answers messages, so QFuse turns those messages into the same FUSE callbacks the filesystem already has.</p></div></div>
{diagram()}</section>

<section class="sec"><div class="sec-head"><p class="label">02 · Ported</p><div>
<h2>Four filesystems you already know, on a QNX target.</h2>
<p>Each one is the upstream release, built with the SDK's <code>qcc</code> against QFuse. The changes are about the operating system,
never about FUSE.</p></div></div><div class="ports">{''.join(cards)}</div></section>

<section class="sec"><div class="sec-head"><p class="label">03 · Get it</p><div>
<h2>Build it with the SDK, or install it on QNX.</h2>
<p>The same release, <code>v0.9.3</code>, two ways in.</p></div></div>
<div class="ways"><div class="way"><p class="label">On a Linux host, with your QNX SDP 8.0</p>
{code_block(build_cmds, 'sh', 'host')}
<p>Cross-compiles the library, the tools and the ports for x86_64 or aarch64le, then you copy them to the
target. <a href="guide/build.html">Build and deploy</a>.</p></div>
<div class="way"><p class="label">On a QNX 8.0 self-hosted system</p>
{code_block(apk_cmds, 'sh', 'qnx')}
<p>Built natively with QNX's clang and <code>abuild</code>, tested on both architectures, and submitted to QNX's package
repository as <a href="https://github.com/qnx-ports/aports/pull/839">qnx-ports/aports#839</a> and
<a href="https://github.com/qnx-ports/aports/pull/840">#840</a>. Until QNX publishes them, build them from
<a href="{REPO}/tree/main/integration/aports">the recipes</a>.</p></div></div></section>

<section class="sec"><div class="sec-head"><p class="label">04 · When it breaks</p><div>
<h2>A filesystem is one process, and QNX treats it like one.</h2>
<p>Each row is a test that ran on QNX 8.0 and is recorded in the repository.</p></div></div>
<ol class="ledger">{ledger}</ol></section>

<section class="sec"><div class="sec-head"><p class="label">05 · Measured</p><div>
<h2>Filesystem work runs at its client's priority.</h2>
<p>Two 1&nbsp;kHz loops share CPU 0 with a filesystem whose callbacks use the processor. The priority-60 loop keeps its timing while the filesystem is busy
and while one of its callbacks is stalled; the priority-10 loop, at the clients' own priority, falls behind.</p></div></div>
<div class="rt"><p class="rt-legend"><span><i class="sw-hi"></i>priority-60 loop, median lateness</span><span><i class="sw-lo"></i>priority-10 loop, median lateness</span></p>
{chart}<ul class="rt-pass">{''.join('<li>%s</li>' % html.escape(p) for p in passes)}</ul>
<p class="note">{html.escape(turns[0].upper() + turns[1:]) if turns else ''}{('; ' + html.escape(late)) if late else ''}. QNX 8.0 in QEMU on a laptop: emulator timings, not a real-time guarantee.
Source: <a href="proof/demo-current.txt">demo-current.txt</a>.</p></div></section>

<section class="sec teaser"><div class="sec-head"><p class="label">06 · Codelab</p>
<h2>Port the exFAT driver in {total} minutes.</h2><p>Seven added lines, one mount, one deliberate kill, and a volume that macOS
and Linux still accept afterwards. Progress is saved in your browser as you go.</p>
<div class="cta"><a class="btn primary" href="codelab/index.html">Open the codelab <span class="arr">&rarr;</span></a></div></div>
<ol class="steps">{step_list}</ol></section>

<section class="sec"><div class="sec-head"><p class="label">07 · Upstream</p><div>
<h2>Fixes go back where they belong.</h2><p>The ports stay small because the porting changes were offered to their projects, with a note of what was tested.</p></div></div>
<ul class="up">{upstream}</ul></section>

<div class="scope"><p class="label">Scope, plainly</p><p><strong>Experimental.</strong> Verified on QNX 8.0 in QEMU on x86_64 and aarch64le; no physical
board has been tested. A tested subset of the FUSE 3 high-level API with root-managed mounts. No safety or hard-real-time claim, and not a replacement
for a qualified QNX filesystem. The <a href="guide/profile.html">supported profile</a> lists the exact boundaries.</p></div>
</div></main>'''
    write('index.html', page('QFuse: Linux FUSE filesystems on QNX 8.0', body, 0, '',
                             'Linux FUSE filesystems as native QNX 8.0 resource managers. exFAT, SSHFS, bindfs and s3fs, tested on QNX 8.0.'))


def write(relative, text):
    path = OUT / relative
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(text)


def main():
    if OUT.exists():
        shutil.rmtree(OUT)
    OUT.mkdir(parents=True)
    (OUT / 'site.css').write_text(CSS.strip() + '\n')
    (OUT / 'site.js').write_text(JS.strip() + '\n')
    (OUT / '.nojekyll').write_text('')
    shutil.copytree(ROOT / 'docs' / 'assets', OUT / 'assets')
    steps = build_codelab()
    build_guides(steps)
    count = build_proofs()
    build_home(count, steps)
    pages = sorted(p.relative_to(OUT) for p in OUT.rglob('*.html'))
    broken = []
    for p in OUT.rglob('*.html'):
        for target in re.findall(r'(?:href|src)="([^"#:]+)(?:#[^"]*)?"', p.read_text()):
            if not (p.parent / html.unescape(target)).resolve().exists():
                broken.append('%s -> %s' % (p.relative_to(OUT), target))
    if broken:
        raise SystemExit('Broken local links:\n  ' + '\n  '.join(sorted(set(broken))))
    print('Built %d pages and %d test-run files into %s' % (len(pages), count, OUT))


if __name__ == '__main__':
    main()
