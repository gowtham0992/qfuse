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
    while i < len(lines):
        line = lines[i]
        stripped = line.strip()
        fence = re.match(r'^(\s*)(```+|~~~+)\s*([\w+-]*)', line)
        if fence:
            flush_paragraph(paragraph)
            marker, lang, indent = fence.group(2), fence.group(3), len(fence.group(1))
            body, i = [], i + 1
            while i < len(lines) and not lines[i].strip().startswith(marker):
                body.append(lines[i][indent:] if lines[i][:indent].strip() == '' else lines[i])
                i += 1
            i += 1
            label = {'sh': 'shell', 'bash': 'shell', 'console': 'shell', 'text': 'output'}.get(lang, lang)
            out.append('<div class="code"%s><pre><code>%s</code></pre></div>' % (
                ' data-lang="%s"' % html.escape(label) if label else '', html.escape('\n'.join(body))))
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


# ------------------------------------------------------------------ layout --

CSS = r'''
:root{--ink:#0b1118;--text:#1d2935;--muted:#566474;--faint:#8593a1;--line:#dfe5ea;--soft:#f3f6f8;
--paper:#ffffff;--accent:#0f766e;--accent-soft:#e3f3f1;--warn:#b45309;--warn-soft:#fdf3e3;--code:#0e1620;
--code-text:#d9e3ec;--radius:6px;--rail:248px;--measure:44rem}
@media (prefers-color-scheme:dark){:root{--ink:#eef3f7;--text:#d4dde5;--muted:#9aaab8;--faint:#6f7f8d;
--line:#24313d;--soft:#121b24;--paper:#0b1118;--accent:#5fd3bf;--accent-soft:#11302d;--warn:#f0b35b;
--warn-soft:#2c2112;--code:#070c11;--code-text:#d9e3ec}}
*{box-sizing:border-box}html{-webkit-text-size-adjust:100%}
body{margin:0;background:var(--paper);color:var(--text);font:16px/1.6 -apple-system,BlinkMacSystemFont,"SF Pro Text","Segoe UI","Helvetica Neue",Arial,sans-serif}
a{color:var(--accent);text-underline-offset:.18em;text-decoration-thickness:1px}
a:hover{text-decoration-thickness:2px}
:focus-visible{outline:2px solid var(--accent);outline-offset:2px;border-radius:2px}
code,pre{font-family:ui-monospace,"SF Mono",Menlo,Consolas,monospace;font-size:.88em}
:not(pre)>code{background:var(--soft);border:1px solid var(--line);padding:.08em .35em;border-radius:4px;color:var(--ink);overflow-wrap:anywhere}
.top{position:sticky;top:0;z-index:5;display:flex;align-items:center;gap:24px;height:56px;padding:0 24px;
background:color-mix(in srgb,var(--paper) 92%,transparent);backdrop-filter:blur(8px);border-bottom:1px solid var(--line)}
.top .brand{display:flex;align-items:center;gap:10px;color:var(--ink);text-decoration:none;font-weight:650;letter-spacing:-.01em}
.top .brand img{width:26px;height:26px}
.top nav{display:flex;gap:20px;font-size:14px}
.top nav a{color:var(--muted);text-decoration:none}.top nav a:hover,.top nav a[aria-current]{color:var(--ink)}
.top .repo{margin-left:auto;font-size:14px;color:var(--muted);text-decoration:none;border:1px solid var(--line);padding:5px 12px;border-radius:var(--radius)}
.top .repo:hover{color:var(--ink);border-color:var(--faint)}
.shell{display:grid;grid-template-columns:var(--rail) minmax(0,1fr);max-width:1180px;margin:0 auto}
.rail{position:sticky;top:56px;align-self:start;height:calc(100vh - 56px);overflow:auto;padding:32px 20px 32px 24px;border-right:1px solid var(--line)}
.rail h2{font-size:12px;letter-spacing:.08em;text-transform:uppercase;color:var(--faint);margin:0 0 12px;font-weight:600}
.rail ol,.rail ul{list-style:none;margin:0;padding:0}
.rail li a{display:flex;gap:10px;align-items:baseline;padding:7px 10px;margin:0 -10px;border-radius:var(--radius);color:var(--muted);text-decoration:none;font-size:14px;line-height:1.35}
.rail li a:hover{background:var(--soft);color:var(--ink)}
.rail li a[aria-current]{background:var(--accent-soft);color:var(--ink);font-weight:600}
.rail .n{flex:0 0 22px;height:22px;border-radius:50%;border:1px solid var(--line);display:inline-grid;place-items:center;font-size:12px;font-variant-numeric:tabular-nums;color:var(--faint)}
.rail a[aria-current] .n{background:var(--accent);border-color:var(--accent);color:var(--paper)}
.rail .t{flex:1}.rail .min{color:var(--faint);font-size:12px;font-variant-numeric:tabular-nums}
.rail .group{margin-top:28px}
main{padding:48px 56px 96px;min-width:0}
.page{max-width:var(--measure)}
.eyebrow{font-size:13px;font-weight:600;letter-spacing:.04em;color:var(--accent);margin:0 0 10px}
h1{font-size:40px;line-height:1.12;letter-spacing:-.025em;color:var(--ink);margin:0 0 20px;font-weight:700}
h2{font-size:24px;line-height:1.25;letter-spacing:-.015em;color:var(--ink);margin:56px 0 14px;font-weight:650}
h3{font-size:18px;line-height:1.35;color:var(--ink);margin:36px 0 10px;font-weight:650}
h4{font-size:16px;color:var(--ink);margin:28px 0 8px}
h1+p,.lede{font-size:18px;color:var(--muted)}
.anchor{margin-left:8px;color:var(--faint);text-decoration:none;opacity:0;font-weight:400}
h2:hover .anchor,h3:hover .anchor,.anchor:focus{opacity:1}
p,ul,ol{margin:0 0 16px}li{margin:4px 0}li>ul,li>ol{margin:4px 0 0}
strong{color:var(--ink);font-weight:650}
.code{position:relative;margin:20px 0 24px}
.code pre{margin:0;background:var(--code);color:var(--code-text);padding:16px 18px;border-radius:var(--radius);overflow:auto;line-height:1.55}
.code[data-lang]::before{content:attr(data-lang);position:absolute;top:-9px;left:14px;font:600 11px/18px -apple-system,sans-serif;letter-spacing:.06em;text-transform:uppercase;color:var(--faint);background:var(--paper);padding:0 6px}
.code button{position:absolute;top:8px;right:8px;font:500 12px/1 -apple-system,sans-serif;color:var(--code-text);background:transparent;border:1px solid #2b3946;border-radius:4px;padding:5px 8px;cursor:pointer;opacity:.7}
.code button:hover{opacity:1;border-color:#4b5b69}.code button[data-done]{color:#5fd3bf;border-color:#5fd3bf}
.table{overflow-x:auto;margin:20px 0 24px;border:1px solid var(--line);border-radius:var(--radius)}
table{border-collapse:collapse;width:100%;font-size:14px}
th,td{text-align:left;vertical-align:top;padding:10px 14px;border-bottom:1px solid var(--line)}
th{background:var(--soft);color:var(--ink);font-weight:600}tr:last-child td{border-bottom:0}
blockquote{margin:20px 0;padding:12px 16px;border-left:3px solid var(--warn);background:var(--warn-soft);border-radius:0 var(--radius) var(--radius) 0}
blockquote p:last-child{margin:0}
img{max-width:100%;height:auto;border-radius:var(--radius)}
details{margin:16px 0}summary{cursor:pointer;color:var(--ink);font-weight:600}
.steps-nav{display:flex;justify-content:space-between;gap:16px;margin-top:64px;padding-top:24px;border-top:1px solid var(--line)}
.steps-nav a{display:block;padding:14px 18px;border:1px solid var(--line);border-radius:var(--radius);text-decoration:none;min-width:0;flex:1}
.steps-nav a:hover{border-color:var(--accent)}
.steps-nav small{display:block;color:var(--faint);font-size:12px;letter-spacing:.04em;text-transform:uppercase}
.steps-nav span{color:var(--ink);font-weight:600}
.steps-nav .next{text-align:right}
.progress{height:3px;background:var(--line);border-radius:2px;margin:0 0 28px;overflow:hidden}
.progress i{display:block;height:100%;background:var(--accent)}
.meta{display:flex;flex-wrap:wrap;gap:8px 20px;font-size:14px;color:var(--muted);margin:-4px 0 28px}
.hero{padding:72px 0 40px;max-width:46rem}
.hero h1{font-size:52px;line-height:1.06;letter-spacing:-.03em}
.hero p{font-size:20px;color:var(--muted);max-width:38rem}
.actions{display:flex;flex-wrap:wrap;gap:12px;margin-top:28px}
.btn{display:inline-block;padding:11px 18px;border-radius:var(--radius);font-weight:600;text-decoration:none;font-size:15px;border:1px solid var(--line);color:var(--ink)}
.btn.primary{background:var(--accent);border-color:var(--accent);color:var(--paper)}
.btn:hover{border-color:var(--accent)}.btn.primary:hover{filter:brightness(1.08)}
.home{max-width:1080px;margin:0 auto;padding:0 32px 96px}
.facts{display:grid;grid-template-columns:repeat(3,minmax(0,1fr));gap:0;border:1px solid var(--line);border-radius:var(--radius);margin:16px 0 64px}
.facts div{padding:22px 22px 20px;border-right:1px solid var(--line)}.facts div:last-child{border:0}
.facts b{display:block;font-size:30px;line-height:1.1;letter-spacing:-.02em;color:var(--ink);font-variant-numeric:tabular-nums}
.facts span{display:block;color:var(--muted);font-size:14px;margin-top:6px}
.home h2{margin-top:64px}
.cards{display:grid;grid-template-columns:repeat(2,minmax(0,1fr));gap:16px}
.cards a{display:block;padding:18px 20px;border:1px solid var(--line);border-radius:var(--radius);text-decoration:none;color:var(--text)}
.cards a:hover{border-color:var(--accent)}.cards b{display:block;color:var(--ink);margin-bottom:4px}
.cards span{font-size:14px;color:var(--muted)}
.proofs td:first-child{white-space:nowrap}
footer{border-top:1px solid var(--line);color:var(--faint);font-size:13px;padding:24px 32px;text-align:center}
.menu{display:none}
@media (max-width:900px){.shell{grid-template-columns:1fr}.rail{position:static;height:auto;border-right:0;border-bottom:1px solid var(--line);padding:20px 16px}
.rail.collapsible{display:none}.rail.collapsible[data-open]{display:block}
.menu{display:inline-block;margin-left:auto;font:500 14px/1 -apple-system,sans-serif;background:none;border:1px solid var(--line);border-radius:var(--radius);padding:7px 10px;color:var(--ink)}
.top{padding:0 16px;gap:14px}.top .brand span{display:none}.top nav{gap:14px}.top .repo{display:none}
main{padding:28px 16px 72px}h1{font-size:30px}.hero{padding:40px 0 24px}.hero h1{font-size:36px}.hero p{font-size:17px}
.home{padding:0 16px 72px}.facts{grid-template-columns:1fr}.facts div{border-right:0;border-bottom:1px solid var(--line)}.cards{grid-template-columns:1fr}
.steps-nav{flex-direction:column}.steps-nav .next{text-align:left}}
@media (prefers-reduced-motion:no-preference){a,.btn,.cards a,.steps-nav a{transition:border-color .15s ease-out,background-color .15s ease-out,color .15s ease-out}}
'''

JS = r'''
document.querySelectorAll('.code').forEach(function(block){
  if(!navigator.clipboard)return;
  var b=document.createElement('button');b.type='button';b.textContent='Copy';
  b.addEventListener('click',function(){navigator.clipboard.writeText(block.querySelector('code').innerText).then(function(){
    b.textContent='Copied';b.setAttribute('data-done','');setTimeout(function(){b.textContent='Copy';b.removeAttribute('data-done')},1600)})});
  block.appendChild(b)});
var m=document.querySelector('.menu'),r=document.querySelector('.rail.collapsible');
if(m&&r)m.addEventListener('click',function(){var o=r.toggleAttribute('data-open');m.setAttribute('aria-expanded',o)});
document.addEventListener('keydown',function(e){if(e.target.closest('input,textarea'))return;
  var a=document.querySelector(e.key==='ArrowRight'?'.steps-nav .next':e.key==='ArrowLeft'?'.steps-nav .prev':null);if(a)location=a.href});
'''


def page(title, body, depth, current='', rail='', description=''):
    up = '../' * depth
    nav = [('codelab/index.html', 'Codelab', 'codelab'), ('guide/usage.html', 'Guides', 'guide'),
           ('proof/index.html', 'Test runs', 'proof')]
    links = ''.join('<a href="%s%s"%s>%s</a>' % (up, href, ' aria-current="page"' if key == current else '', label)
                    for href, label, key in nav)
    menu = '<button class="menu" type="button" aria-expanded="false">Contents</button>' if rail else ''
    shell = ('<div class="shell">%s<main id="main">%s</main></div>' % (rail, body)) if rail else body
    return '''<!doctype html>
<html lang="en"><head><meta charset="utf-8"><meta name="viewport" content="width=device-width,initial-scale=1">
<title>%s</title><meta name="description" content="%s"><meta name="color-scheme" content="light dark">
<link rel="icon" href="%sassets/qfuse-mark.svg"><link rel="stylesheet" href="%ssite.css">
<meta property="og:title" content="%s"><meta property="og:description" content="%s"><meta property="og:image" content="%sassets/qfuse-social.png">
</head><body>
<header class="top"><a class="brand" href="%sindex.html" aria-label="QFuse home"><img src="%sassets/qfuse-mark.svg" alt=""><span>QFuse</span></a>
<nav>%s</nav>%s<a class="repo" href="%s">Source on GitHub</a></header>
%s
<footer>QFuse: Linux FUSE filesystems as native QNX 8.0 resource managers. MIT licensed. Every figure on this site comes from a recorded run in the repository.</footer>
<script src="%ssite.js"></script></body></html>
''' % (html.escape(title), html.escape(description), up, up, html.escape(title), html.escape(description), up,
       up, up, links, menu, REPO, shell, up)


# ------------------------------------------------------------------- pages --

def build_codelab():
    text = (GUIDE / 'codelab.md').read_text()
    title_line, _, rest = text.partition('\n')
    title = title_line.lstrip('# ').replace('Codelab: ', '')
    sections = re.split(r'^## ', rest, flags=re.M)
    intro, steps = sections[0], []
    for s in sections[1:]:
        head, _, body = s.partition('\n')
        m = re.match(r'(\d+)\.\s+(.*?)\s*(?:\((\d+)\s*min\))?$', head.strip())
        if m:
            steps.append({'n': m.group(1), 'title': m.group(2), 'min': m.group(3), 'body': body, 'head': head})
        else:
            steps.append({'n': '', 'title': head.strip(), 'min': None, 'body': body, 'head': head})
    for i, s in enumerate(steps):
        s['file'] = '%02d-%s' % (i + 1, slug(s['title']))[:60]
        s['file'] = s['file'].rstrip('-')
    anchors = {slug(s['head']): s['file'] for s in steps}
    total = sum(int(s['min']) for s in steps if s['min'])

    def rail(current):
        items = []
        overview = '<li><a href="index.html"%s><span class="n">&#9656;</span><span class="t">Overview</span></a></li>' % (
            ' aria-current="page"' if current is None else '')
        items.append(overview)
        for s in steps:
            items.append('<li><a href="%s.html"%s><span class="n">%s</span><span class="t">%s</span>%s</a></li>' % (
                s['file'], ' aria-current="step"' if current is s else '', s['n'] or '&middot;',
                inline(s['title'], lambda t: t), '<span class="min">%s min</span>' % s['min'] if s['min'] else ''))
        return '<aside class="rail collapsible" aria-label="Codelab steps"><h2>Codelab &middot; %d min</h2><ol>%s</ol></aside>' % (
            total, ''.join(items))

    links = Links(1, anchors)
    body, _ = markdown(intro, links)
    first = steps[0]
    overview = ('<div class="page"><p class="eyebrow">Codelab &middot; about %d minutes of steps</p><h1>%s</h1>%s'
                '<div class="actions"><a class="btn primary" href="%s.html">Start with step 1</a>'
                '<a class="btn" href="../guide/porting.html">Porting guide</a></div></div>') % (
        total, inline(title, links), body, first['file'])
    write('codelab/index.html', page('QFuse codelab', overview, 1, 'codelab', rail(None),
                                     'Bring a Linux FUSE filesystem to QNX 8.0, step by step.'))
    numbered = [s for s in steps if s['n']]
    for i, s in enumerate(steps):
        content, _ = markdown(s['body'], links, heading_shift=0)
        prev = steps[i - 1] if i else None
        nxt = steps[i + 1] if i + 1 < len(steps) else None
        done = (numbered.index(s) + 1) if s in numbered else len(numbered)
        nav = '<nav class="steps-nav" aria-label="Previous and next step">'
        nav += ('<a class="prev" href="%s.html"><small>Previous</small><span>%s</span></a>' % (prev['file'], inline(prev['title'], links))
                if prev else '<a class="prev" href="index.html"><small>Back</small><span>Overview</span></a>')
        nav += ('<a class="next" href="%s.html"><small>Next</small><span>%s</span></a>' % (nxt['file'], inline(nxt['title'], links))
                if nxt else '<a class="next" href="../guide/porting.html"><small>Next</small><span>Port your own filesystem</span></a>')
        nav += '</nav>'
        eyebrow = ('Step %s of %d' % (s['n'], len(numbered))) if s['n'] else 'After the codelab'
        meta = '<div class="meta"><span>%s minutes</span></div>' % s['min'] if s['min'] else ''
        bar = '<div class="progress" role="progressbar" aria-valuemin="0" aria-valuemax="%d" aria-valuenow="%d"><i style="width:%d%%"></i></div>' % (
            len(numbered), done, round(100 * done / len(numbered)))
        html_body = '<div class="page">%s<p class="eyebrow">%s</p><h1>%s</h1>%s%s%s</div>' % (
            bar, eyebrow, inline(s['title'], links), meta, content, nav)
        write('codelab/%s.html' % s['file'], page('%s · QFuse codelab' % re.sub(r'`', '', s['title']), html_body, 1,
                                                 'codelab', rail(s), 'QFuse codelab: ' + s['title']))
    return steps


def build_guides(steps):
    anchors = {slug(s['head']): s['file'] for s in steps}
    for name, short in GUIDES:
        if name == 'codelab':
            continue
        source = (GUIDE / (name + '.md')).read_text()
        title_line, _, rest = source.partition('\n')
        title = title_line.lstrip('# ').strip()
        links = Links(1, anchors)
        body, headings = markdown(rest, links)
        toc = ''.join('<li><a href="#%s"><span class="t">%s</span></a></li>' % (hid, inline(text, lambda t: t))
                      for level, text, hid in headings if level == 2)
        guide_list = ''.join('<li><a href="%s"%s><span class="t">%s</span></a></li>' % (
            '../codelab/index.html' if n == 'codelab' else n + '.html', ' aria-current="page"' if n == name else '', s)
            for n, s in GUIDES)
        rail = '<aside class="rail collapsible" aria-label="Guides"><h2>Guides</h2><ul>%s</ul>%s</aside>' % (
            guide_list, '<div class="group"><h2>On this page</h2><ul>%s</ul></div>' % toc if toc else '')
        content = '<div class="page"><p class="eyebrow">Guide</p><h1>%s</h1>%s</div>' % (inline(title, links), body)
        write('guide/%s.html' % name, page('%s · QFuse' % title, content, 1, 'guide', rail, title))


def build_proofs():
    rows = []
    (OUT / 'proof').mkdir(parents=True, exist_ok=True)
    for path in sorted(PROOF.iterdir()):
        if not path.is_file() or path.suffix not in ('.txt', '.json', '.tsv', '.cast'):
            continue
        shutil.copyfile(path, OUT / 'proof' / path.name)
        first = ''
        if path.suffix == '.txt':
            for line in path.read_text(errors='replace').splitlines():
                if line.strip():
                    first = line.strip()
                    break
        rows.append('<tr><td><a href="%s">%s</a></td><td>%s</td><td>%s</td></tr>' % (
            html.escape(path.name), html.escape(path.name), html.escape(first[:160]),
            '{:,} B'.format(path.stat().st_size)))
    body = ('<div class="page" style="max-width:64rem"><p class="eyebrow">Evidence</p><h1>Recorded test runs</h1>'
            '<p class="lede">Every claim in the guides points to one of these files: the output of a run, kept as it was '
            'printed, including the runs that failed on an earlier build. Most are from the QNX 8.0 guests; a few are '
            'Linux reference runs or build records, and say so in their first line. %d files.</p>'
            '<div class="table proofs"><table><thead><tr><th>File</th><th>What it records</th><th style="text-align:right">Size</th>'
            '</tr></thead><tbody>%s</tbody></table></div></div>') % (len(rows), ''.join(rows))
    body = body.replace('<td>{', '<td style="text-align:right">{')
    write('proof/index.html', page('Recorded test runs · QFuse', '<main id="main" class="home" style="padding-top:48px">%s</main>' % body,
                                   1, 'proof', '', 'Every recorded QNX test run behind the QFuse guides.'))
    return len(rows)


def build_home(proof_count):
    readme = (ROOT / 'README.md').read_text()
    # The ported-filesystems table, as the README states it.
    table = re.search(r'(\| You want to \|.*?)\n\n', readme, re.S)
    links = Links(0)
    ported, _ = markdown(table.group(1), links) if table else ('', None)
    micro = re.search(r'## What the microkernel adds\n(.*?)\n\| Situation', readme, re.S)
    micro_table = re.search(r'(\| Situation \|.*?)\n\n', readme, re.S)
    micro_html, _ = markdown(micro_table.group(1), links) if micro_table else ('', None)
    guides = ''.join('<a href="%s"><b>%s</b><span>%s</span></a>' % (href, title, text) for href, title, text in [
        ('codelab/index.html', 'Codelab', 'Port the exFAT driver in eight steps, then kill it and watch it come back.'),
        ('guide/usage.html', 'Usage', 'qfuse-mount, supervised restart, deadlines, the priority ceiling and the cache.'),
        ('guide/porting.html', 'Porting', 'What a FUSE filesystem needs on QNX, and the four ports done so far.'),
        ('guide/profile.html', 'Supported profile', 'Exactly which parts of the FUSE 3 API are provided, and where they stop.'),
        ('guide/architecture.html', 'Architecture', 'How FUSE callbacks become QNX resource-manager messages.'),
        ('guide/verification.html', 'Verification', 'What each test shows, and the failing run kept for every fix.'),
    ])
    body = '''<div class="home">
<section class="hero"><p class="eyebrow">Open-source port for QNX 8.0</p>
<h1>Linux FUSE filesystems, as native QNX resource managers.</h1>
<p>QFuse is a <code>libfuse3</code> for QNX 8.0. A filesystem written for Linux's FUSE API compiles against it and
mounts as an ordinary QNX path, served by its own process. No kernel module and no shared daemon.</p>
<div class="actions"><a class="btn primary" href="codelab/index.html">Start the codelab</a>
<a class="btn" href="guide/usage.html">Read the guides</a><a class="btn" href="%s">Source on GitHub</a></div></section>
<div class="facts"><div><b>4</b><span>filesystems ported: exFAT, SSHFS, bindfs and s3fs</span></div>
<div><b>2</b><span>changes merged upstream, in the exFAT driver and in bindfs</span></div>
<div><b>%d</b><span>recorded runs, kept exactly as printed, on QNX 8.0 x86_64 and aarch64le guests and Linux for reference</span></div></div>
<h2>Ported and tested</h2>%s
<h2>What the microkernel adds</h2><p>A filesystem here is one ordinary process, and QNX treats it like one. Each row is a recorded test on QNX 8.0.</p>%s
<h2>Guides</h2><div class="cards">%s</div>
<h2>Limits</h2><p>Verified on QNX 8.0 in QEMU only; no physical board has been tested. A subset of the FUSE 3 high-level
API. Timing figures are medians on an emulator, not real-time guarantees. The <a href="guide/profile.html">supported profile</a>
lists the exact boundaries.</p></div>''' % (REPO, proof_count, ported, micro_html, guides)
    write('index.html', page('QFuse: Linux FUSE filesystems on QNX 8.0', body, 0, '', '',
                             'Linux FUSE filesystems as native QNX 8.0 resource managers.'))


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
    build_home(count)
    pages = sorted(p.relative_to(OUT) for p in OUT.rglob('*.html'))
    # Every local link must resolve.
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
