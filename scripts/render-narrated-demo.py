#!/usr/bin/env python3
"""Render a recorded demo as a narrated, captioned MP4 (Pillow, ffmpeg, macOS say).

Each scene of the recording (marked "=== title ===") is matched to a narration
entry. The scene lasts as long as its narration; its real terminal output is
replayed in real time, or compressed in time when it ran longer, and silences
longer than --max-wait seconds are shortened to that. Output text is never
altered. Captions repeat the narration for viewers without sound.
"""
import argparse
import json
from pathlib import Path
import re
import subprocess
import tempfile
import textwrap
from PIL import Image, ImageDraw, ImageFont

p = argparse.ArgumentParser(description=__doc__)
p.add_argument('cast', type=Path)
p.add_argument('narration', type=Path)
p.add_argument('output', type=Path)
p.add_argument('--voice', default='Samantha')
p.add_argument('--rate', type=int, default=172)
p.add_argument('--audio-dir', type=Path, help='use recorded narration instead of the say voice: one file per '
               'narration entry, named 01-..., 02-... in narration order (mp3, wav, m4a or aiff)')
p.add_argument('--font', default='/System/Library/Fonts/Menlo.ttc')
p.add_argument('--target-note', default='QNX 8.0 aarch64le in QEMU, four CPUs')
p.add_argument('--intro-frames', type=Path, help='directory of 1920x1080 PNG frames at 30 per second '
               '(scripts/render-intro.mjs) shown in place of the opening title card')
p.add_argument('--max-wait', type=float, default=2.5, help='longest silence kept between outputs, in seconds')
a = p.parse_args()

ANSI = re.compile(r'\x1b\[[0-?]*[ -/]*[@-~]')
records = [json.loads(s) for s in a.cast.read_text().splitlines()]
events = [(r[0], ANSI.sub('', r[2]).replace('\r', '')) for r in records[1:] if r[1] == 'o']
narration = json.loads(a.narration.read_text())
by_scene = {n['scene']: n for n in narration}

# Locate scene markers in the output stream and assign every character a time.
text, times = '', []
for t, chunk in events:
    text += chunk
    times.extend([t] * len(chunk))
marks = [(m.group(1), m.start(), m.end()) for m in re.finditer(r'=== (.*?) ===', text)]
if not marks: raise SystemExit('No scene markers in the recording')
missing = [title for title, _, _ in marks if title not in by_scene]
if missing: raise SystemExit('No narration for scenes: ' + ', '.join(missing))
end_time = events[-1][0]
scenes = []
for i, (title, start, body) in enumerate(marks):
    stop = marks[i + 1][1] if i + 1 < len(marks) else len(text)
    t0 = times[start]
    t1 = times[stop - 1] if stop > start else t0
    # Shorten long silences (a test measuring, a sleep) so the screen is not empty.
    chars, shown, last = [], 0.0, t0
    for k in range(body, stop):
        shown += min(times[k] - last, a.max_wait)
        last = times[k]
        chars.append((shown, text[k]))
    scenes.append({'title': title, 'span': max(shown, 0.01), 'chars': chars})

work = Path(tempfile.mkdtemp(prefix='qfuse-narration.'))
order = {n['scene']: i + 1 for i, n in enumerate(narration)}
def speak(key, words):
    clip = None
    if a.audio_dir:
        found = sorted(f for f in a.audio_dir.glob('%02d-*' % order[key])
                       if f.suffix.lower() in ('.mp3', '.wav', '.m4a', '.aiff'))
        if not found: raise SystemExit('No narration audio for "%s": expected %02d-*.mp3 in %s' % (key, order[key], a.audio_dir))
        clip = found[0]
    else:
        clip = work / f'{len(list(work.iterdir()))}.aiff'
        subprocess.run(['say', '-v', a.voice, '-r', str(a.rate), '-o', str(clip), words], check=True)
    seconds = float(subprocess.check_output(['ffprobe', '-v', 'error', '-show_entries', 'format=duration',
                                             '-of', 'csv=p=0', str(clip)], text=True))
    return clip, seconds

timeline, clips, clock = [], [], 0.0
def add(kind, entry, extra):
    global clock
    clip, seconds = speak(entry['scene'], entry['say'])
    length = max(seconds + extra, 5.0)
    clips.append((clip, clock + 0.4))
    timeline.append({'kind': kind, 'start': clock, 'length': length, 'caption': entry['caption'], 'speech': seconds})
    clock += length
add('intro', by_scene['intro'], 1.4)
intro_frames = sorted(a.intro_frames.glob('f*.png')) if a.intro_frames else []
if intro_frames:
    # The animation plays once at its own speed and holds its last frame until the narration ends.
    timeline[0]['length'] = clock = max(timeline[0]['length'], len(intro_frames) / 30)
for s in scenes:
    entry = by_scene[s['title']]
    add('scene', entry, 1.2)
    item = timeline[-1]
    item.update(s)
    # Real time when it fits in 90% of the scene; otherwise compress to fit.
    item['scale'] = min(1.0, 0.9 * item['length'] / s['span'])
add('outro', by_scene['outro'], 2.5)
duration = clock
print(f'Total duration: {duration:.1f} s')
# Where each part starts, for captions and descriptions that point into the video.
for item in timeline:
    start = int(item['start'])
    print(f"  {start // 60}:{start % 60:02d}  {item.get('title', item['kind'])}")
if duration >= 179: raise SystemExit('Narrated video would reach three minutes; shorten the narration')

width, height, fps = 1920, 1080, 30 if intro_frames else 15
font = ImageFont.truetype(a.font, 24); small = ImageFont.truetype(a.font, 21)
big = ImageFont.truetype(a.font, 44); caption_font = ImageFont.truetype(a.font, 27)
INK, DIM, ACCENT, PANEL, EDGE, BG = '#eaf0f5', '#83a5bb', '#70e5cf', '#111c27', '#284152', '#0b1118'
silent = work / 'video.mp4'
encoder = subprocess.Popen(['ffmpeg', '-y', '-loglevel', 'error', '-f', 'rawvideo', '-pixel_format', 'rgb24',
    '-video_size', f'{width}x{height}', '-framerate', str(fps), '-i', '-', '-an', '-c:v', 'libx264',
    '-preset', 'medium', '-crf', '20', '-pix_fmt', 'yuv420p', str(silent)], stdin=subprocess.PIPE)

def line_color(line):
    if line.startswith('QNX $'): return '#f2c879'
    if line.startswith(('laptop $', 'Mac $')): return '#9fc8ff'
    if line.startswith(('PASS', '+ ')): return ACCENT
    if line.startswith(('FAIL', '- ')): return '#ff8a80'
    return INK

def draw_caption(draw, words):
    lines = textwrap.wrap(words, width=96)
    top = height - 70 - 40 * len(lines)
    draw.rectangle((0, top - 18, width, height - 52), fill='#05090d')
    for j, line in enumerate(lines):
        draw.text((80, top + j * 40), line, font=caption_font, fill=INK)

# The logo, if it has been generated (scripts/make-logo.py). Its badge has
# the same background colour as the video.
mark_file = Path(__file__).resolve().parents[1] / 'docs/assets/qfuse-mark-512.png'
mark = None
if mark_file.is_file():
    badge = Image.open(mark_file).convert('RGBA')
    mark = Image.alpha_composite(Image.new('RGBA', badge.size, BG), badge).convert('RGB')
if mark:
    mark_small = mark.resize((64, 64), Image.LANCZOS)
    mark_large = mark.resize((360, 360), Image.LANCZOS)

frames = int(duration * fps) + 1
for frame in range(frames):
    t = frame / fps
    item = next(x for x in timeline if x['start'] <= t < x['start'] + x['length'] or x is timeline[-1])
    if item['kind'] == 'intro' and intro_frames:
        picture = Image.open(intro_frames[min(int(t * 30), len(intro_frames) - 1)]).convert('RGB')
        draw_caption(ImageDraw.Draw(picture), item['caption'])
        encoder.stdin.write(picture.tobytes())
        continue
    picture = Image.new('RGB', (width, height), BG); draw = ImageDraw.Draw(picture)
    if mark:
        picture.paste(mark_small, (60, 30))
    draw.text((132 if mark else 64, 36), 'QFuse', font=big, fill=INK)
    draw.text((358 if mark else 290, 54), "Linux's FUSE filesystems as native QNX 8.0 resource managers", font=small, fill=DIM)
    draw.line((64, 110, width - 64, 110), fill=EDGE, width=2)
    if item['kind'] == 'intro':
        draw.text((96, 210), 'Linux filesystems, running on QNX.', font=big, fill=ACCENT)
        if mark:
            picture.paste(mark_large, (width - 64 - 360, 190))
        for j, line in enumerate(['exFAT, SSHFS, bindfs and s3fs: the Linux drivers, almost unchanged',
                                  'Each one an ordinary QNX process: kill it and its supervisor restarts it',
                                  'A stalled or killed filesystem cannot hang the target',
                                  'Real terminal output from ' + a.target_note]):
            draw.text((96, 330 + j * 64), line, font=font, fill=INK if j < 3 else DIM)
    elif item['kind'] == 'outro':
        if mark:
            picture.paste(mark_large, (width - 64 - 360, 190))
        draw.text((96, 210), 'github.com/gowtham0992/qfuse', font=big, fill=ACCENT)
        for j, line in enumerate(['Experimental. Tested subset of the FUSE 3 high-level API.',
                                  '242 regression checks pass on x86_64 and aarch64le, in QEMU.',
                                  'Packages: qnx-ports/aports #839, #840. Codelab: qnx/codelabs #101.',
                                  'No hardware, hard-real-time or safety claim.']):
            draw.text((96, 330 + j * 64), line, font=font, fill=INK if j < 3 else DIM)
    else:
        draw.text((64, 134), item['title'], font=font, fill=ACCENT)
        elapsed = (t - item['start']) / item['scale']
        shown = ''.join(c for at, c in item['chars'] if at <= elapsed).lstrip('\n')
        lines = []
        for line in shown.splitlines():
            lines.extend(textwrap.wrap(line, width=120, replace_whitespace=False, drop_whitespace=False) or [''])
        draw.rounded_rectangle((55, 182, width - 55, 818), radius=14, fill=PANEL, outline=EDGE, width=2)
        for j, line in enumerate(lines[-19:]):
            draw.text((80, 202 + j * 32), line, font=font, fill=line_color(line))
    draw_caption(draw, item['caption'])
    draw.text((64, height - 40), 'Actual terminal output; long waits shortened, scene timing follows the narration. Emulated target: no hardware timing claim.',
              font=small, fill=DIM)
    encoder.stdin.write(picture.tobytes())
encoder.stdin.close()
if encoder.wait(): raise SystemExit('Video encoder failed')

inputs, filters = [], []
for k, (clip, at) in enumerate(clips):
    inputs += ['-i', str(clip)]
    filters.append(f'[{k + 1}:a]adelay={int(at * 1000)}|{int(at * 1000)}[a{k}]')
mix = ''.join(f'[a{k}]' for k in range(len(clips)))
filters.append(f'{mix}amix=inputs={len(clips)}:normalize=0,apad[aout]')
subprocess.run(['ffmpeg', '-y', '-loglevel', 'error', '-i', str(silent)] + inputs +
               ['-filter_complex', ';'.join(filters), '-map', '0:v', '-map', '[aout]', '-c:v', 'copy',
                '-c:a', 'aac', '-b:a', '160k', '-shortest', '-movflags', '+faststart', str(a.output)], check=True)
print(a.output.resolve())
