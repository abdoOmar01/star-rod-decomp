"""Reads a --pace-log: were the frames shown evenly, and did the sound ever run dry?"""
import sys

rows = [l.split() for l in open(sys.argv[1])][30:]
t = [float(r[1]) for r in rows]
gaps = [b - a for a, b in zip(t, t[1:])]
wait = [int(r[2]) for r in rows]
s = sorted(gaps)
print("%d frames, %.3f per second" % (len(gaps), 1000 * len(gaps) / (t[-1] - t[0])))
print("time between frames: middle %.2f ms, 1%% below %.2f, 1%% above %.2f, longest %.2f" % (
    s[len(s) // 2], s[len(s) // 100], s[-len(s) // 100], s[-1]))
print("frames shown twice (over 25 ms):", sum(g > 25 for g in gaps))
print("sound samples waiting: least %d, most %d" % (min(wait), max(wait)))
