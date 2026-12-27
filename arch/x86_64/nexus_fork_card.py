"""Render an offline Nexus Fork lesson. Only static, CSP-hashed code runs in the browser."""
from base64 import b64encode
from hashlib import sha256
from html import escape

import nexus_fork_package as package

MAX_CHAPTERS = 12
MAX_COURSE_BYTES = 2 << 20


_STYLE = """
:root {
  color-scheme: dark;
  --ink: #f0f4fa;
  --muted: #a6b7cd;
  --mint: #6ae5cb;
  --line: #303e53;
  --panel: #191f2b;
  --mono: "Cascadia Code", Consolas, "Liberation Mono", monospace;
  font: 16px/1.55 "Segoe UI", system-ui, sans-serif;
  background: #11161f;
  color: var(--ink);
}
* { box-sizing: border-box }
[hidden] { display: none !important }
body {
  margin: 0;
  background: radial-gradient(ellipse 60% 520px at 82% 0, #12343d99, transparent);
  min-height: 100vh;
}
main { width: min(1152px, 90%); margin: auto; padding: 0 0 36px }
h1,h2,h3,p,pre,ol { margin: 0 }
header,.brand,.actions,.action,footer,.eyebrow,.reader-heading,.tab { display: flex; align-items: center }
header,footer,.reader-heading { justify-content: space-between }
header { padding: 24px 0; border-bottom: 1px solid var(--line) }
.brand { gap: 10px; font-size: 21px; font-weight: 650; letter-spacing: -.6px }
.brand svg { color: var(--mint) }
.runtime,.stats,footer { font-size: 14px; color: var(--muted) }
.hero { position: relative; isolation: isolate; padding: 43px 0 38px }
.eyebrow {
  color: var(--mint);
  gap: 9px;
  font: 600 14px/1.5 var(--mono);
  overflow-wrap: anywhere;
}
.eyebrow svg { flex-shrink: 0 }
h1 {
  font-size: clamp(2.2rem, 5vw, 4.2rem);
  font-weight: 650;
  letter-spacing: -.045em;
  line-height: 1.1;
  margin: 10px 0 16px;
  overflow-wrap: anywhere;
}
h1,.eyebrow { width: 68% }
.lead { color: #c4d0df; max-width: min(64%, 560px); font-size: 18px }
.art { position: absolute; width: 34%; top: 50%; right: 0; z-index: -1; transform: translateY(-50%) }
.actions { margin: 26px 0 12px; gap: 12px; flex-wrap: wrap }
.action,button { font: inherit; font-size: 15px; font-weight: 650; cursor: pointer }
.action {
  background: var(--mint);
  color: #0c2326;
  padding: 12px 20px;
  gap: 10px;
  border: 1px solid transparent;
  text-decoration: none;
  border-radius: 10px;
  justify-content: center;
}
.action:hover { background: #94f7e0 }
.secondary { background: #202a39; border-color: #40516b; color: var(--ink) }
.secondary:hover { background: #303e53 }
:focus-visible { outline: 3px solid #ffc286; outline-offset: 3px }
.status { color: var(--mint); margin-left: 12px }
.manual { max-width: 600px; margin-top: 16px; color: var(--muted); font-size: 14px }
textarea {
  width: 100%; height: 86px; margin-top: 8px; padding: 10px;
  font: 13px/1.4 var(--mono);
  background: #0d121b;
  color: var(--ink); border: 1px solid var(--line); border-radius: 6px;
}
.workspace { display: grid; grid-template-columns: minmax(0,1fr) minmax(285px, 31%); gap: 28px; align-items: start }
.reader { background: #0d121b; border: 1px solid var(--line); border-radius: 16px; overflow: hidden }
.reader-heading { padding: 18px 22px; gap: 12px; background: var(--panel) }
h2 { font-size: 19px; letter-spacing: -.02em; line-height: 1.25 }
.reader-heading span { color: var(--muted); font: 13px var(--mono) }
.tabs { display: flex; overflow-x: auto; padding: 0 12px; background: var(--panel); border-bottom: 1px solid var(--line) }
.tab {
  flex-shrink: 0;
  padding: 10px 14px 14px;
  border-bottom: 2px solid transparent;
  gap: 8px;
  color: var(--muted);
  text-decoration: none;
  font: 14px var(--mono);
}
.tab bdi { max-width: min(16rem, 60vw); overflow: hidden; text-overflow: ellipsis }
.tab:hover { color: var(--ink) }
.tab[aria-selected=true] { border-color: var(--mint); color: var(--mint) }
.tab:focus-visible,pre:focus-visible { outline-offset: -4px }
.source h3 { font: 14px var(--mono); margin: 18px 22px 0; color: var(--mint); overflow-wrap: anywhere }
pre {
  display: flex;
  tab-size: 4;
  font: 14px/1.72 var(--mono);
  min-height: 218px;
  max-height: min(60vh, 560px);
  padding: 20px 22px 28px;
  white-space: pre;
  overflow: auto;
}
pre code { font: inherit; color: #e1edfc }
.lines { text-align: right; color: #7588a4; user-select: none; margin-right: 20px }
aside { padding: 15px 0 0 8px; color: var(--muted) }
aside h2,strong { color: var(--ink) }
ol { list-style: none; counter-reset: step; padding: 0 }
li { position: relative; margin-top: 17px; padding-left: 37px; font-size: 15px }
li::before {
  counter-increment: step;
  content: counter(step);
  position: absolute;
  left: 0;
  top: 1px;
  width: 24px;
  line-height: 24px;
  border-radius: 50%;
  background: #1b393e;
  text-align: center;
  color: var(--mint);
  font: 600 13px/24px var(--mono);
}
aside p { font-size: 14px; margin-top: 18px }
footer { border-top: 1px solid var(--line); margin-top: 34px; padding-top: 20px; align-items: start; gap: 20px }
footer p { max-width: 590px }
details { max-width: 340px; min-width: 160px }
summary { color: #c7d5e7; cursor: pointer }
details code { display: block; margin-top: 8px; font: 13px/1.5 var(--mono); overflow-wrap: anywhere }
@media(max-width: 880px) {
  .workspace { grid-template-columns: minmax(0,1fr) }
  aside { padding: 0 }
  .hero { padding: 32px 0 }
  .art { width: 31%; top: 32% }
}
@media(max-width: 680px) {
  header { padding: 17px 0 }
  .runtime { font-size: 12px }
  .brand { font-size: 18px; gap: 5px }
  .art { display: none }
  h1,.eyebrow { width: 100% }
  .lead { max-width: none; font-size: 16px }
  .action { flex: 1 1 auto; padding: 12px 14px }
  .reader-heading { padding: 16px }
  .reader-heading span { display: none }
  pre { padding: 16px; font-size: 13px }
  .lines { margin-right: 12px }
  .status { display: block; margin-left: 0 }
  footer { flex-direction: column }
}
"""

_SCRIPT = """
'use strict';
function setupLesson(lesson) {
  const bar = lesson.querySelector('.tabs');
  const tabs = Array.from(bar.querySelectorAll('a'));
  const panels = Array.from(lesson.querySelectorAll('.source'));
  bar.setAttribute('role', 'tablist');
  function select(index) {
    tabs.forEach((tab, i) => {
      const chosen = i === index;
      tab.setAttribute('aria-selected', String(chosen));
      tab.tabIndex = chosen ? 0 : -1;
      panels[i].hidden = !chosen;
    });
  }
  tabs.forEach((tab, i) => {
    const panel = panels[i];
    tab.setAttribute('role', 'tab');
    tab.setAttribute('aria-controls', panel.id);
    panel.setAttribute('role', 'tabpanel');
    panel.setAttribute('aria-labelledby', tab.id);
    panel.querySelector('h3').hidden = true;
    const count = panel.querySelector('code').textContent.split(/\\r\\n?|\\n/).length;
    if (count <= 5000) {
      const lines = document.createElement('span');
      lines.className = 'lines';
      lines.setAttribute('aria-hidden', 'true');
      lines.textContent = Array.from({length: count}, (_, n) => n + 1).join('\\n');
      panel.querySelector('pre').prepend(lines);
    }
    tab.addEventListener('click', event => {
      event.preventDefault();
      select(i);
    });
    tab.addEventListener('keydown', event => {
      let next;
      if (event.key === 'ArrowLeft') next = (i + tabs.length - 1) % tabs.length;
      else if (event.key === 'ArrowRight') next = (i + 1) % tabs.length;
      else if (event.key === 'Home') next = 0;
      else if (event.key === 'End') next = tabs.length - 1;
      else return;
      event.preventDefault();
      select(next);
      tabs[next].focus();
    });
  });
  select(0);

  const copy = lesson.querySelector('.copy-link');
  if (copy) {
    const status = lesson.querySelector('.status');
    const manual = lesson.querySelector('.manual');
    const value = lesson.querySelector('.link-value');
    copy.hidden = false;
    copy.addEventListener('click', async () => {
      try {
        await navigator.clipboard.writeText(value.value);
        status.textContent = 'Data link copied.';
        manual.hidden = true;
      } catch {
        manual.hidden = false;
        value.focus();
        value.select();
        status.textContent = 'Select Copy or press Ctrl+C.';
      }
    });
  }
}
document.querySelectorAll('.lesson').forEach(setupLesson);
"""

_COURSE_STYLE = """
#timeline {
  display: flex;
  overflow-x: auto;
  padding: 4px 0 12px;
  margin-bottom: 12px;
  scrollbar-color: #40516b transparent;
  scrollbar-width: thin;
}
#timeline a {
  flex: 1 0 9rem;
  min-width: 0;
  position: relative;
  text-decoration: none;
  padding: 26px 8px 12px 16px;
  color: var(--muted);
  font-size: 13px;
  border-radius: 9px;
}
#timeline a::before {
  content: "";
  position: absolute;
  inset: 13px 0 auto;
  height: 2px;
  background: #40516b;
}
#timeline a:first-child::before { left: 22px }
#timeline a:last-child::before { right: calc(100% - 22px) }
#timeline a::after {
  content: "";
  position: absolute;
  left: 16px; top: 8px;
  width: 8px; height: 8px;
  border: 2px solid #7588a4;
  border-radius: 50%;
  background: #11161f;
}
#timeline bdi {
  display: block;
  white-space: nowrap;
  overflow: hidden;
  text-overflow: ellipsis;
  margin-top: 3px;
  font: 600 16px var(--mono);
  color: var(--ink);
}
#timeline a:hover { background: #202a39 }
#timeline a:focus-visible { outline-offset: -4px }
#timeline a[aria-current] { background: #1b393e; color: #b8efe5 }
#timeline a[aria-current] bdi { color: var(--mint) }
#timeline a[aria-current]::after { border-color: var(--mint); background: var(--mint); box-shadow: 0 0 0 5px #6ae5cb25 }
.chapter { scroll-margin-top: 132px; border-top: 1px solid var(--line) }
.chapter .actions { margin: 0 }
.chapter .stats { margin-top: 7px }
.chapter .manual { margin: 0 0 20px }
.chapter-heading {
  display: flex;
  flex-wrap: wrap;
  justify-content: space-between;
  align-items: center;
  gap: 16px;
  padding: 22px 0;
}
.chapter-heading h2 { display: flex; align-items: center; gap: 10px; overflow-wrap: anywhere }
.chapter-heading h2 svg { color: var(--mint); flex-shrink: 0 }
@media(max-width: 680px) {
  #timeline a { flex-basis: 7rem }
  .chapter .actions { width: 100% }
}
"""

_COURSE_SCRIPT = """
const timeline = document.getElementById('timeline');
const chapters = Array.from(document.querySelectorAll('.chapter'));
const links = Array.from(timeline.querySelectorAll('a'));
function showChapter() {
  const index = Math.max(0, chapters.findIndex(chapter => '#' + chapter.id === location.hash));
  chapters.forEach((chapter, i) => {
    chapter.hidden = i !== index;
    if (i === index) links[i].setAttribute('aria-current', 'step');
    else links[i].removeAttribute('aria-current');
  });
  const track = timeline.getBoundingClientRect();
  const marker = links[index].getBoundingClientRect();
  if (marker.left < track.left || marker.right > track.right) {
    timeline.scrollLeft += marker.left - track.left + (marker.width - track.width) / 2;
  }
}
window.addEventListener('hashchange', showChapter);
showChapter();
"""


def _hash(source):
    return 'sha256-' + b64encode(sha256(source.encode()).digest()).decode('ascii')


def _icon(path, size=19):
    return (f'<svg aria-hidden="true" width="{size}" height="{size}" viewBox="0 0 24 24" '
            'stroke="currentColor" fill="none" stroke-width="1.8" stroke-linecap="round" '
            f'stroke-linejoin="round"><path d="{path}"/></svg>')


_DOWNLOAD = _icon('M12 3v12m-5-5 5 5 5-5M4 15v5h16v-5')
_LINK = _icon('M10 14l4-4M8 10l-3 3a4.25 4.25 0 0 0 6 6l3-3m-4-8 3-3a4.25 4.25 0 0 1 6 6l-3 3')
_FILE = _icon('M14 3H5v18h14V8zM14 3v5h5M9 12h6m-6 4h4', 16)
_CLOCK = _icon('M12 3a9 9 0 1 1 0 18 9 9 0 0 1 0-18M12 7v5l3 2', 17)
_LOGO = _icon('M6 8v8m0-1 12-5V8M6 2a3 3 0 1 0 0 6 3 3 0 0 0 0-6M6 16a3 3 0 1 0 0 6 3 3 0 0 0 0-6'
              'M18 2a3 3 0 1 0 0 6 3 3 0 0 0 0-6', 28)
_ART = """
<svg class="art" aria-hidden="true" viewBox="0 0 400 230" fill="none">
  <defs>
    <pattern id="grid" patternUnits="userSpaceOnUse" width="20" height="20">
      <circle cx="10" cy="10" r="1.4" fill="#6ae5cb" opacity=".26"/>
    </pattern>
    <radialGradient id="glow">
      <stop stop-color="#6ae5cb" stop-opacity=".34"/><stop offset="1" stop-color="#6ae5cb" stop-opacity="0"/>
    </radialGradient>
  </defs>
  <rect x="20" y="20" width="360" height="190" fill="url(#grid)"/>
  <path d="M45 150H330" stroke="#49677c" stroke-width="3" stroke-linecap="round"/>
  <path d="M70 150H130C180 150 170 70 220 70H310" stroke="#6ae5cb" stroke-width="4"/>
  <g stroke-width="4" fill="#162d36">
    <circle stroke="#6ae5cb" cx="70" cy="150" r="9"/>
    <circle stroke="#6ae5cb" cx="130" cy="150" r="9"/>
    <circle stroke="#49677c" cx="230" cy="150" r="9"/>
    <circle stroke="#49677c" cx="330" cy="150" r="9"/>
    <circle stroke="#6ae5cb" cx="220" cy="70" r="9"/>
  </g>
  <circle cx="310" cy="70" r="70" fill="url(#glow)"/>
  <circle cx="310" cy="70" r="30" stroke="#6ae5cb" opacity=".4"/>
  <circle cx="310" cy="70" r="15" fill="#6ae5cb"/>
  <path d="M304 70l4 4 8-8" stroke="#10242d" stroke-width="3" stroke-linecap="round" stroke-linejoin="round"/>
</svg>
"""


def _reader(files, prefix):
    tabs, panels = [], []
    for i, (name, data) in enumerate(files.items()):
        label = escape(name)
        # HTML folds literal carriage returns into LF. Character references preserve
        # them and a nested code element preserves a leading line break in pre.
        text = escape(data.decode('utf-8')).replace('\r', '&#13;')
        tabs.append(f'<a class="tab" id="{prefix}tab-{i}" href="#{prefix}file-{i}" title="{label}">'
                    f'{_FILE}<bdi>{label}</bdi></a>')
        panels.append(f'<section class="source" id="{prefix}file-{i}"><h3>{label}</h3>'
                      f'<pre tabindex="0" aria-label="{label}"><code>{text}</code></pre></section>')
    return (f'<nav class="tabs" id="{prefix}tabs" aria-label="Project files">' + ''.join(tabs) + '</nav>'
            + ''.join(panels))


def _page(title, content, *, course=False):
    style = _STYLE + (_COURSE_STYLE if course else '')
    script = _SCRIPT + (_COURSE_SCRIPT if course else '')
    policy = ("default-src 'none'; base-uri 'none'; form-action 'none'; "
              f"script-src '{_hash(script)}'; style-src '{_hash(style)}'")
    return f"""<!doctype html>
<html lang="en">
<head>
<meta charset="utf-8">
<meta http-equiv="Content-Security-Policy" content="{policy}">
<meta name="referrer" content="no-referrer">
<meta name="viewport" content="width=device-width, initial-scale=1">
<title>{escape(title)} | Nexus Fork</title>
<style>{style}</style>
</head>
<body>
<main>
  <header>
    <div class="brand">{_LOGO} Nexus Fork</div>
    <span class="runtime">Aurora Lab v1</span>
  </header>
{content}
</main>
<script>{script}</script>
</body>
</html>
"""


def _lesson(blob, title, chapter, files, index=0):
    # Prefixes and fragment targets are always built from the chapter number.
    prefix = f'chapter-{index}-' if index else ''
    payload = b64encode(blob).decode('ascii')
    digest = sha256(blob).hexdigest()
    download_name = f'lesson-{digest[:12]}.nxfork'
    size = f'{len(blob):,} bytes' if len(blob) < 1024 else f'{len(blob) / 1024:,.1f} KiB'
    count = '1 file' if len(files) == 1 else f'{len(files)} files'
    copy = manual = paste = ''
    try:
        link = package.link(blob)
    except ValueError:
        pass  # Larger lessons travel only as files.
    else:
        copy = f'<button type="button" id="{prefix}copy-link" class="action secondary copy-link" hidden>{_LINK} Copy data link</button>'
        manual = (f'<div id="{prefix}manual" class="manual" hidden><label for="{prefix}link-value">Copy the selected data link into Nexus Fork.</label>'
                  f'<textarea class="link-value" id="{prefix}link-value" readonly spellcheck="false">{escape(link)}</textarea></div>')
        paste = ' For a copied link, choose <strong>Paste data link</strong> instead.'
    actions = f"""<div class="actions">
      <a id="{prefix}download" class="action" download="{download_name}" href="data:application/octet-stream;base64,{payload}">{_DOWNLOAD} Download .nxfork</a>
      {copy}
    </div>"""
    stats = (f'<p class="stats">{count} &middot; {size} &middot; Works offline'
             f'<span class="status" id="{prefix}status" role="status"></span></p>')
    if index:
        article = f'<article id="chapter-{index}" class="lesson chapter" aria-labelledby="{prefix}time">'
        heading = f"""<div class="chapter-heading">
      <div><h2 id="{prefix}time">{_CLOCK} <bdi>{escape(chapter)}</bdi></h2>{stats}</div>
      {actions}
    </div>
    {manual}"""
    else:
        article = '<article class="lesson">'
        chapter_line = f'{_CLOCK} <bdi>{escape(chapter)}</bdi>' if chapter else 'NEXUSOS LESSON'
        heading = f"""<section class="hero">
      {_ART}
      <div class="eyebrow">{chapter_line}</div>
      <h1><bdi>{escape(title)}</bdi></h1>
      <p class="lead">Follow along in your own NexusOS desktop. Edit the files locally and save a checkpoint to return to later.</p>
      {actions}
      {stats}
      {manual}
    </section>"""
    return f"""{article}
  {heading}
  <div class="workspace">
    <section class="reader" aria-label="Lesson files">
      <div class="reader-heading"><h2>Project files</h2><span>/home/nexus/Project</span></div>
      {_reader(files, prefix)}
    </section>
    <aside>
      <h2>Open on Windows</h2>
      <ol>
        <li>In Nexus Fork, choose <strong>Import package</strong> and select the downloaded file.{paste}</li>
        <li>Review the files and name your copy. Select <strong>Import lesson</strong>, then <strong>Launch desktop</strong>.</li>
        <li>Choose a file and click <strong>Edit in Notes</strong>. Save with Ctrl+S and shut down before creating a checkpoint.</li>
      </ol>
      <p>Requires the Nexus Fork launcher and Aurora Lab runtime on your PC.</p>
    </aside>
  </div>
  <footer>
    <p>Anyone with a copy can read these files. This lesson is unsigned. Review code before running it. The checksum can detect a changed package but cannot verify the author.</p>
    <details><summary>Package SHA-256</summary><code>{digest}</code></details>
  </footer>
</article>"""


def render(blob: bytes) -> str:
    """Return UTF-8 HTML with a literal package download. No embedded project text runs."""
    title, chapter, files = package.unpack(blob)
    return _page(title, _lesson(blob, title, chapter, files))


def render_course(blobs: list[bytes]) -> str:
    """Combine chapters in the creator's chosen order. Every package remains independent."""
    if not isinstance(blobs, list) or not 2 <= len(blobs) <= MAX_CHAPTERS:
        raise ValueError(f'Choose 2 to {MAX_CHAPTERS} lessons for a course.')
    if any(not isinstance(blob, bytes) for blob in blobs) or sum(map(len, blobs)) > MAX_COURSE_BYTES:
        raise ValueError('Choose Nexus Fork packages up to 2 MiB in total.')
    lessons = [package.unpack(blob) for blob in blobs]
    title = lessons[0][0]
    if any(name != title for name, _, _ in lessons):
        raise ValueError('All lessons in a course must have the same title.')
    labels = {chapter.strip() for _, chapter, _ in lessons}
    if '' in labels or len(labels) != len(lessons):
        raise ValueError('Give every chapter a different label or timestamp.')

    links, chapters = [], []
    for i, (blob, (_, chapter, files)) in enumerate(zip(blobs, lessons), 1):
        links.append(f'<a href="#chapter-{i}" aria-controls="chapter-{i}" title="{escape(chapter)}">'
                     f'Chapter {i:02}<bdi>{escape(chapter)}</bdi></a>')
        chapters.append(_lesson(blob, title, chapter, files, i))
    intro = f"""<section class="hero">
    {_ART}
    <div class="eyebrow">NEXUSOS COURSE &middot; {len(lessons)} CHAPTERS</div>
    <h1><bdi>{escape(title)}</bdi></h1>
    <p class="lead">Choose a chapter to open its project in your own NexusOS desktop. Each chapter starts a separate copy.</p>
  </section>
  <nav id="timeline" aria-label="Chapters">{''.join(links)}</nav>"""
    return _page(title, intro + ''.join(chapters), course=True)
