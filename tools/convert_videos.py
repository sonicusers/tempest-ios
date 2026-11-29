#!/usr/bin/env python3
"""Convert the game's Indeo-5 AVI videos (.zmp files that are really AVI) to H.264 so iOS can decode them.

Usage: python3 convert_videos.py <extracted Tempest folder>

Writes <file>.mp4 next to every video (e.g. CD1/Map/1.zmp -> CD1/Map/1.zmp.mp4). Needs ffmpeg in PATH.
Copy the whole folder (including the new .mp4 files) to the iPhone afterwards.
"""
import os
import subprocess
import sys


def is_avi(path):
    try:
        with open(path, 'rb') as f:
            h = f.read(12)
        return h[:4] == b'RIFF' and h[8:12] == b'AVI '
    except OSError:
        return False


def real_duration(path):
    """Seconds of the real AVI, or None. prolo.ZMP has ~22 s of leftover data behind the RIFF end that must not be converted."""
    import struct
    try:
        size = os.path.getsize(path)
        with open(path, 'rb') as f:
            h = f.read(12 + 12 + 8 + 56)
        riff_end = struct.unpack('<I', h[4:8])[0] + 8
        if riff_end + 16 >= size:
            return None
        usec, = struct.unpack('<I', h[32:36])
        frames, = struct.unpack('<I', h[48:52])
        return usec * frames / 1e6 if usec and frames else None
    except (OSError, struct.error):
        return None


def main():
    if len(sys.argv) < 2:
        print(__doc__)
        return 1
    root = sys.argv[1]
    todo = []
    for d, _, files in os.walk(root):
        for n in files:
            p = os.path.join(d, n)
            if not n.lower().endswith('.mp4') and is_avi(p) and not os.path.exists(p + '.mp4'):
                todo.append(p)
    print(f'{len(todo)} videos to convert')
    for i, p in enumerate(todo, 1):
        print(f'[{i}/{len(todo)}] {p}')
        dur = real_duration(p)
        extra = ['-t', '%.3f' % dur] if dur else []
        r = subprocess.run(['ffmpeg', '-v', 'error', '-y', '-i', p] + extra + ['-c:v', 'libx264',
                            '-pix_fmt', 'yuv420p', '-c:a', 'aac', '-b:a', '128k', '-crf', '18', '-movflags', '+faststart',
                            '-f', 'mp4', p + '.mp4'])
        if r.returncode != 0:
            print('  failed')
    return 0


if __name__ == '__main__':
    sys.exit(main())
