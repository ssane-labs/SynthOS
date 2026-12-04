#!/usr/bin/env python3
"""Packs a word list (one UTF-8 word per line) into a SynthOS spelling dictionary: the line "SYNDICT1", then the
words sorted bytewise, each as one byte (how many bytes it shares with the word before) and the rest, ending in \\n.
usage: tools/mkdict.py words.txt out.dic"""
import sys

words = sorted({w.strip().encode() for w in open(sys.argv[1], encoding="utf-8") if w.strip()})
out = bytearray(b"SYNDICT1\n")
prev = b""
for w in words:
    if b"\n" in w or len(w) > 63:
        continue
    p = 0
    while p < min(len(w), len(prev)) and w[p] == prev[p]:
        p += 1
    out += bytes([p]) + w[p:] + b"\n"
    prev = w
open(sys.argv[2], "wb").write(out)
