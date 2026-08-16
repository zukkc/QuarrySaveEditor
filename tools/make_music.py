#!/usr/bin/env python3
"""make_music.py - build src/music.bin from a source track.

Produces a seamlessly looping, pre-attenuated mono PCM buffer that the app can
hand straight to waveOut with WHDR_BEGINLOOP / WHDR_ENDLOOP. Decoding happens
here rather than at runtime, so the app needs no MP3 decoder at all.

    QMUS | u32 sampleCount | u32 sampleRate | zlib(int16 mono PCM)

The loop is made seamless by folding the tail onto the head with an equal-power
crossfade. Verify by comparing the wrap discontinuity |last - first| against the
median adjacent-sample delta: if the wrap is the smaller of the two, the seam is
inaudible.
"""
import subprocess, sys, zlib, struct
import numpy as np

SRC   = sys.argv[1] if len(sys.argv) > 1 else "imgs/Under_the_Floorboards.mp3"
OUT   = "src/music.bin"
RATE  = 22050          # matches the sfx device format
FADE  = 0.400          # seconds of crossfade at the loop seam
GAIN  = 0.10           # 1/10, baked in so it does not depend on driver volume
HEAD  = 0.045          # seconds of leading silence to drop

pcm = subprocess.run(
    ["ffmpeg", "-v", "error", "-i", SRC, "-ac", "1", "-ar", str(RATE),
     "-f", "s16le", "-"], check=True, stdout=subprocess.PIPE).stdout
a = np.frombuffer(pcm, dtype="<i2").astype(np.float32) / 32768.0
a = a[int(HEAD * RATE):]

X = int(RATE * FADE)
body = a[:len(a) - X].copy()
tail = a[len(a) - X:]
t = np.linspace(0, 1, X, dtype=np.float32)
body[:X] = body[:X] * np.sqrt(t) + tail * np.sqrt(1 - t)
loop = body * GAIN

wrap = abs(float(loop[-1] - loop[0]))
med  = float(np.median(np.abs(np.diff(loop))))
print("loop %.2fs  peak %.3f" % (len(loop) / RATE, float(np.abs(loop).max())))
print("seam: wrap step %.5f vs median step %.5f -> %s"
      % (wrap, med, "inaudible" if wrap <= med else "AUDIBLE, retune FADE"))

out = np.clip(loop * 32767, -32768, 32767).astype("<i2")
z = zlib.compress(out.tobytes(), 9)
with open(OUT, "wb") as f:
    f.write(b"QMUS")
    f.write(struct.pack("<II", len(out), RATE))
    f.write(z)
print("wrote %s: %d KB" % (OUT, (12 + len(z)) // 1024))
