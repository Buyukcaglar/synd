"""Make the game's Movies folder from upscaled cutscene videos (the high-resolution cutscenes, src/game/movies.c).

    python tools/import_movies.py SRC_DIR [--out DIR] [--height 2160] [--crf 16] [--copy]

SRC_DIR holds the upscaled versions of the files tools/export_cutscenes.py wrote (searched with its
subfolders).  A file is recognised by the start of its name, so what an upscaler appends does not matter:
MENDWIN_prob4.mp4 is MENDWIN, INTRO_frames_4k.mov is the intro.  The intro must be INTRO_frames (the frames
of the animation file): the game writes its text itself, in its language.  INTRO.mp4 "as played" is skipped.

Every file is written as DIR/NAME.mp4 the way the game's player wants it:
  - H.264 High, yuv420p, no sound (the game plays its own), a key frame every 12 frames and no B-frames, so
    any frame is reached quickly;
  - 4:3, at most --height lines (2160: a 4K screen shows the picture 2880x2160).  The exported videos have
    square pixels (16:10); the game's screen is 4:3, so the picture is stretched here once, with a good filter.
--copy only copies and renames (for files that already are what the player can decode).

Put the folder next to Syndicate64.exe as "Movies" (or give it with --movie-dir).  Needs ffmpeg and ffprobe.
"""
import json
import os
import shutil
import subprocess
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import fli  # noqa: E402

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
GAME = os.path.join(ROOT, '_references', 'dos')
VIDEO = ('.mp4', '.mov', '.mkv', '.avi', '.webm', '.m4v')


def animations():
    """name -> frame count; American Revolt's own versions as NAME_AR (as export_cutscenes.py names them)"""
    out, body = {}, {}
    for game, tag in (('SYNDICAT', ''), ('DATADISK', '_AR')):
        d = os.path.join(GAME, game, 'DATA')
        for f in sorted(os.listdir(d)):
            p = os.path.join(d, f)
            if not f.upper().endswith('.DAT') or not fli.is_fli(p):
                continue
            data = open(p, 'rb').read()
            name = f[:-4].upper()
            if body.get(name) == data:
                continue
            label = name + (tag if name in body else '')
            body.setdefault(name, data)
            out[label] = fli.header(data)[1]
    return out


def recognise(stem, names):
    """the animation a file name stands for: the longest known name it starts with"""
    s = stem.upper()
    if s.startswith('INTRO_FRAMES'):
        return 'INTRO'
    best = None
    for n in names:
        if s.startswith(n) and (len(s) == len(n) or not s[len(n)].isalnum()) and (best is None or len(n) > len(best)):
            best = n
    if best is not None and s[len(best):len(best) + 3] == '_AR' and best + '_AR' in names:
        best += '_AR'
    return best


def probe(path):
    r = subprocess.run(['ffprobe', '-v', 'error', '-select_streams', 'v:0', '-count_frames', '-show_entries',
                        'stream=width,height,nb_read_frames,codec_name,pix_fmt', '-of', 'json', path],
                       capture_output=True, text=True)
    try:
        s = json.loads(r.stdout)['streams'][0]
        return int(s['width']), int(s['height']), int(s['nb_read_frames']), s.get('codec_name', '?'), s.get('pix_fmt', '?')
    except (KeyError, IndexError, ValueError):
        return None


def main():
    args = sys.argv[1:]
    opt = {'--out': os.path.join(ROOT, 'out', 'Movies'), '--height': '2160', '--crf': '16'}
    for k in list(opt):
        if k in args:
            i = args.index(k)
            opt[k] = args[i + 1]
            del args[i:i + 2]
    copy = '--copy' in args
    args = [a for a in args if not a.startswith('--')]
    if len(args) != 1:
        raise SystemExit(__doc__)
    if shutil.which('ffmpeg') is None or shutil.which('ffprobe') is None:
        raise SystemExit('ffmpeg and ffprobe must be on the PATH')
    names = animations()
    out = os.path.abspath(opt['--out'])
    os.makedirs(out, exist_ok=True)
    found = {}
    for base, _, files in os.walk(args[0]):
        for f in sorted(files):
            stem, ext = os.path.splitext(f)
            if ext.lower() not in VIDEO:
                continue
            name = recognise(stem, names)
            if name is None:
                print('skipped %s: not one of the game\'s animations' % f)
            elif stem.upper().startswith('INTRO') and not stem.upper().startswith('INTRO_FRAMES'):
                print('skipped %s: the intro as played; the game needs INTRO_frames' % f)
            elif name in found:
                print('skipped %s: %s is already taken from %s' % (f, name, os.path.basename(found[name])))
            else:
                found[name] = os.path.join(base, f)
    done = 0
    for name in sorted(found):
        src, dst = found[name], os.path.join(out, name + '.mp4')
        info = probe(src)
        if info is None:
            print('%s: cannot be read by ffprobe, skipped' % os.path.basename(src))
            continue
        w, h, n, codec, pix = info
        note = ''
        if n % names[name] != 0:
            note = ' (WARNING: %d frames is not a multiple of the animation\'s %d: frames added or dropped? ' \
                   'It is matched by time and may be a frame off)' % (n, names[name])
        if copy:
            shutil.copyfile(src, dst)
        else:
            oh = min(h, int(opt['--height'])) // 2 * 2
            ow = oh * 4 // 3 // 2 * 2
            cmd = ['ffmpeg', '-hide_banner', '-loglevel', 'error', '-y', '-i', src, '-an', '-map', '0:v:0',
                   '-vf', 'scale=%d:%d:flags=lanczos:out_color_matrix=bt709:out_range=tv,setsar=1,format=yuv420p' % (ow, oh),
                   '-c:v', 'libx264', '-preset', 'slow', '-crf', opt['--crf'], '-profile:v', 'high',
                   '-g', '12', '-bf', '0', '-fps_mode', 'passthrough',
                   '-colorspace', 'bt709', '-color_primaries', 'bt709', '-color_trc', 'bt709', '-color_range', 'tv',
                   '-movflags', '+faststart', dst]
            if subprocess.run(cmd).returncode != 0:
                print('%s: ffmpeg failed' % os.path.basename(src))
                continue
        done += 1
        print('%-12s <- %s  %dx%d %s, %d frames for %d%s' % (name + '.mp4', os.path.basename(src), w, h, codec, n,
                                                           names[name], note))
    print('%d movies in %s' % (done, out))
    missing = [n for n in ('INTRO', 'MENDWIN', 'MENDLOSE', 'MGAMEWIN', 'MLOSEGAM') if n not in found]
    if missing:
        print('no video for: ' + ', '.join(missing))


if __name__ == '__main__':
    main()
