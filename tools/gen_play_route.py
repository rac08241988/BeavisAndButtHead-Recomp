#!/usr/bin/env python3
import random, sys
# Writes a headless input script: title -> 1 PLAYER GO -> couch intro -> location
# select (0 school, 1 Turbo Mall 2000, 2 hospital, 3 streets; Left cycles) ->
# seeded random play, with a scene dump every <dump_every> frames. Used for
# coverage capture (docs/PORTING_NOTES.md, "Beavis and Butt-Head: AOT coverage").
# gen_play_route.py <seed> <location_index> <play_frames> <dump_every>: title -> 1P -> intro -> location -> random play
seed, loc, frames, every = int(sys.argv[1]), int(sys.argv[2]), int(sys.argv[3]), int(sys.argv[4])
r = random.Random(seed)
out = ["turbo on", "wait 5800", "press start 4", "wait 150", "press start 4", "wait 2900", "dump menu"]
for _ in range(loc):
    out += ["press left 4", "wait 60"]
out += ["dump menu_sel", "press start 4", "wait 400", "dump enter"]
moves = ["right", "left", "up", "down", "right+b", "left+b", "right+y", "b", "y", "a", "x", "right+a", "l", "r", "up+right", "down+right", "up+left", "down+left", "start"]
weights = [10, 4, 4, 4, 5, 2, 5, 6, 6, 4, 3, 3, 1, 1, 3, 3, 2, 2, 0]
t, nd = 0, every
while t < frames:
    m = r.choices(moves, weights)[0]
    n = 4 if m == "start" else r.choice([2, 4, 8, 16, 30, 60])
    out.append(f"press {m} {n}")
    if m == "start": out += ["wait 60", "press start 4"]; n += 64
    t += n + 1
    if t >= nd: out.append(f"dump p{nd}"); nd += every
out.append("quit")
print("\n".join(out))
