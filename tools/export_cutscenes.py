"""Export the games' cutscenes as MP4 files, as sources for AI upscaling.

    python tools/export_cutscenes.py [--out DIR] [--menus] [--no-intro-capture] [name ...]

The pictures come straight from the animation files (tools/fli.py), so every frame is the original 320x200
picture with nothing lost.  Two files are written for each cutscene:

    <out>/native-lossless/NAME.mp4   320x200, H.264 lossless RGB (libx264rgb, QP 0): pixel-exact
    <out>/4x-yuv420/NAME.mp4         1280x800 (each pixel 4x4, nearest neighbour), H.264 High yuv420p BT.709,
                                     CRF 1: plays everywhere; the 4x4 blocks keep the colours of single pixels

Pixels are stored square (320x200); the game showed them on a 4:3 screen (each pixel 1.2 times as tall as
wide), so after upscaling stretch the height by 1.2.

The intro is also captured from the running game (build/synd_headless, the virtual clock) for its timing and
its sound: <out>/.../INTRO.mp4 then holds every animation frame for as long as the game shows it, with the
music and the sound effects.  The other cutscenes have no sound here and play at FPS frames a second.

--menus adds the short menu transitions (MBRIEF, MMAP, ...) into <out>/.../menus/.  Those of fewer than 10
frames have every frame written twice at twice the speed (35 fps), because Topaz Video AI's diffusion models
refuse shorter clips.
Needs ffmpeg on the PATH and the game files in _references/dos.
"""
import os
import shutil
import subprocess
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import fli  # noqa: E402

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
GAME = os.path.join(ROOT, '_references', 'dos')
HEADLESS = os.path.join(ROOT, 'build', 'synd_headless.exe' if os.name == 'nt' else 'synd_headless')

CUTSCENES = ['INTRO', 'MENDWIN', 'MENDLOSE', 'MGAMEWIN', 'MLOSEGAM']
SCALE = 4


def encoders(w, h, fps, out_native, out_big, audio=None):
    """two ffmpeg processes that take RGB frames on stdin"""
    head = ['ffmpeg', '-hide_banner', '-loglevel', 'error', '-y', '-f', 'rawvideo', '-pix_fmt', 'rgb24',
            '-s', '%dx%d' % (w, h), '-r', fps, '-i', '-']
    snd = ['-i', audio, '-c:a', 'aac', '-b:a', '320k', '-shortest'] if audio else []
    tail = ['-movflags', '+faststart']
    native = head + snd + ['-c:v', 'libx264rgb', '-preset', 'veryslow', '-qp', '0', '-pix_fmt', 'gbrp'] + tail
    big = head + snd + [
        '-vf', 'scale=%d:%d:flags=neighbor:out_color_matrix=bt709:out_range=tv,format=yuv420p' % (w * SCALE, h * SCALE),
        '-c:v', 'libx264', '-preset', 'veryslow', '-crf', '1', '-profile:v', 'high',
        '-colorspace', 'bt709', '-color_primaries', 'bt709', '-color_trc', 'bt709', '-color_range', 'tv'] + tail
    return [subprocess.Popen(cmd + [out], stdin=subprocess.PIPE) for cmd, out in ((native, out_native), (big, out_big))]


def encode(frames, w, h, fps, out_native, out_big, audio=None):
    """frames: an iterable of RGB frames (bytes); returns how many were written"""
    for p in (out_native, out_big):
        os.makedirs(os.path.dirname(p), exist_ok=True)
    procs = encoders(w, h, fps, out_native, out_big, audio)
    n = 0
    for f in frames:
        for p in procs:
            p.stdin.write(f)
        n += 1
    for p in procs:
        p.stdin.close()
    for p in procs:
        if p.wait() != 0:
            raise SystemExit('ffmpeg failed')
    return n


# The games' animation player shows a new frame every 4th VGA refresh (70 Hz / 4 = 17.5 a second): measured
# for the menu transitions.  The intro program holds most frames for 8 refreshes.
FPS = '35/2'
INTRO_FPS = '35/4'
MIN_FRAMES = 10     # Topaz Video AI's diffusion models need at least 10 frames


def fli_rgb(path):
    for _, pix, pal in fli.frames(path):
        yield fli.rgb(pix, pal)


def read_bmp(path):
    """an 8-bit BMP of synd_headless as (w, h, RGB bytes)"""
    with open(path, 'rb') as f:
        d = f.read()
    off = int.from_bytes(d[10:14], 'little')
    w, h = int.from_bytes(d[18:22], 'little'), int.from_bytes(d[22:26], 'little')
    table = [bytes((d[54 + 4 * i + 2], d[54 + 4 * i + 1], d[54 + 4 * i])) for i in range(256)]
    row = (w + 3) & ~3
    out = []
    for y in range(h - 1, -1, -1):
        out += [table[v] for v in d[off + y * row:off + y * row + w]]
    return w, h, b''.join(out)


def capture_intro(work):
    """runs the intro in the headless game: every picture it shows, with the time, and the sound"""
    cap, wav = os.path.join(work, 'intro_cap'), os.path.join(work, 'intro.wav')
    if not (os.path.isdir(cap) and os.path.exists(wav)):
        if not os.path.exists(HEADLESS):
            return None, None
        os.makedirs(work, exist_ok=True)
        subprocess.run([HEADLESS, '--game-dir', GAME, '--user-dir', os.path.join(work, 'user'),
                        '--start', r'SYNDICAT\INTRO.EXE', '--seconds', '170', '--virtual-time', '10',
                        '--dump', cap, '--dump-every', '0', '--wav', wav, '--log', os.path.join(work, 'intro.log')],
                       stderr=subprocess.DEVNULL)   # the intro ends with exit code 255
    return cap, wav


def intro_as_played(cap, wav_bytes):
    """the captured pictures at 17.5 frames a second, each taken at the middle of its frame time; the
    length is that of the sound.  Yields RGB frames; .stats is filled at the end."""
    shots = sorted((int(n[6:-4]), n) for n in os.listdir(cap) if n.endswith('.bmp'))
    total = round(wav_bytes / (44100 * 4) * 35 / 2)
    black = bytes(320 * 200 * 3)
    i, cur, used = 0, black, set()
    for k in range(total):
        t = (k + 0.5) * 2000 / 35
        moved = False
        while i < len(shots) and shots[i][0] <= t:
            i += 1
            moved = True
        if moved:
            w, h, cur = read_bmp(os.path.join(cap, shots[i - 1][1]))
            if (w, h) != (320, 200):
                cur = black
        used.add(hash(cur))
        yield cur
    intro_as_played.distinct = len(used)


def main():
    args = sys.argv[1:]
    out = os.path.join(ROOT, 'out', 'cutscenes')
    if '--out' in args:
        i = args.index('--out')
        out = os.path.abspath(args[i + 1])
        del args[i:i + 2]
    menus = '--menus' in args
    capture = '--no-intro-capture' not in args
    names = [a.upper() for a in args if not a.startswith('--')]
    if shutil.which('ffmpeg') is None:
        raise SystemExit('ffmpeg is not on the PATH')
    data = os.path.join(GAME, 'SYNDICAT', 'DATA')
    nat, big = os.path.join(out, 'native-lossless'), os.path.join(out, '%dx-yuv420' % SCALE)

    def paths(name, sub=''):
        return os.path.join(nat, sub, name + '.mp4'), os.path.join(big, sub, name + '.mp4')

    for name in CUTSCENES:
        if names and name not in names:
            continue
        src = os.path.join(data, name + '.DAT')
        if name == 'INTRO':
            cap, wav = capture_intro(os.path.join(out, 'work')) if capture else (None, None)
            if cap:
                n = encode(intro_as_played(cap, os.path.getsize(wav) - 44), 320, 200, FPS, *paths('INTRO'), audio=wav)
                shutil.copyfile(wav, os.path.join(out, 'INTRO.wav'))
                print('INTRO: as played, with its text and sound: %d frames at 17.5 fps (%d different pictures)'
                      % (n, intro_as_played.distinct))
            else:
                print('INTRO: no capture (build/synd_headless is missing or --no-intro-capture)')
            n = encode(fli_rgb(src), 320, 200, INTRO_FPS, *paths('INTRO_frames'))
            print('INTRO_frames: the %d frames of the animation file, no text or sound, 8.75 fps' % n)
        else:
            n = encode(fli_rgb(src), 320, 200, FPS, *paths(name))
            print('%s: %d frames at 17.5 fps, no sound' % (name, n))
    if menus:
        done = {}
        for game, tag in (('SYNDICAT', ''), ('DATADISK', '_AR')):
            d = os.path.join(GAME, game, 'DATA')
            for f in sorted(os.listdir(d)):
                name, p = f[:-4], os.path.join(d, f)
                if not f.endswith('.DAT') or name in CUTSCENES or not fli.is_fli(p):
                    continue
                if names and name not in names:
                    continue
                body = open(p, 'rb').read()
                if done.get(name) == body:      # American Revolt's copy is the same file
                    continue
                label = name + (tag if name in done else '')
                done.setdefault(name, body)
                pics = list(fli_rgb(p))
                # some upscalers refuse clips of fewer than MIN_FRAMES frames: each frame is then written
                # `rep` times at `rep` times the speed, so the clip plays as before
                rep = -(-MIN_FRAMES // len(pics))
                n = encode((f for f in pics for _ in range(rep)), 320, 200, '%d/2' % (35 * rep),
                           *paths(label, 'menus'))
                print('menus/%s: %d frames%s' % (label, n, ' (each of %d written %d times, %g fps)'
                                                 % (len(pics), rep, 17.5 * rep) if rep > 1 else ''))
    print('written to', out)


if __name__ == '__main__':
    main()
