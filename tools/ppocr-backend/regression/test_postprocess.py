#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Mirror of yocr_shim.cpp postprocess_spacing() + regression checks.

The C++ side is authoritative; keep need_space_at() in sync with this file.
Run:
    python3 test_postprocess.py            # unit cases
    python3 test_postprocess.py shim.log   # also preview every change in a log
"""
import re
import sys

SHORT_FUNCTION_WORDS = {
    "to", "in", "of", "at", "by", "on", "or", "as", "is", "it", "be", "we", "he",
    "no", "so", "my", "up", "do", "go", "an", "if", "me", "us",
}


def is_lower(c):
    return "a" <= c <= "z"


def is_upper(c):
    return "A" <= c <= "Z"


def is_alpha(c):
    return is_lower(c) or is_upper(c)


def is_digit(c):
    return "0" <= c <= "9"


def is_math_token(t):
    return any(t.startswith(p) for p in (
        "sin", "cos", "tan", "cot", "sec", "csc", "log", "ln", "lim", "max", "min",
        "exp", "sinh", "cosh", "tanh"))


def need_space_at(s, i):
    if i == 0 or i >= len(s):
        return False
    a, b = s[i - 1], s[i]
    if is_lower(a) and is_digit(b):
        start = i
        while start > 0 and is_alpha(s[start - 1]):
            start -= 1
        tok = s[start:i]
        if len(tok) < 2:
            return False
        lower = sum(1 for c in tok if is_lower(c))
        upper = sum(1 for c in tok if is_upper(c))
        if upper == len(tok):
            return False
        if lower < 2:
            return False
        if len(tok) <= 2:
            return tok in SHORT_FUNCTION_WORDS
        if is_math_token(tok):
            return False
        return True
    if is_digit(a) and is_lower(b):
        end = i
        while end < len(s) and is_lower(s[end]):
            end += 1
        tok = s[i:end]
        if len(tok) < 4:
            return False
        if is_math_token(tok):
            return False
        return True
    return False


def postprocess_spacing(text):
    out = []
    for i, ch in enumerate(text):
        if i > 0 and need_space_at(text, i) and out and out[-1] != " ":
            out.append(" ")
        out.append(ch)
    return "".join(out)


CASES = [
    ("about6 metres", "about 6 metres"),
    ("more than afifth toward the equator.", "more than afifth toward the equator."),
    ("about6 metres uphill or 6kilometres", "about 6 metres uphill or 6 kilometres"),
    ("For30yearsecologists assumed", "For 30 yearsecologists assumed"),
    ("to1 metres and17 kilomet", "to 1 metres and 17 kilomet"),
    ("MP3 player", "MP3 player"),
    ("3D printing", "3D printing"),
    ("COVID19", "COVID19"),
    ("USB3 port", "USB3 port"),
    ("2nd place, 3rd and 4th", "2nd place, 3rd and 4th"),
    ("x2 + a1 = 3d", "x2 + a1 = 3d"),
    ("B2B and A4 paper", "B2B and A4 paper"),
    ("iPhone15 Pro", "iPhone 15 Pro"),
    ("A total of 30years passed.", "A total of 30 years passed."),
    ("2026年1月1日", "2026年1月1日"),
    ("已知f(x)=2sinx+", "已知f(x)=2sinx+"),
    ("已知f(x)=2sin(αx+0)", "已知f(x)=2sin(αx+0)"),
    ("y=x1xo-y1", "y=x1xo-y1"),
    ("3logx and 2yot", "3logx and 2yot"),
    ("9mm and 6km", "9mm and 6km"),
    ("paragraph3 and CO2levels", "paragraph 3 and CO2 levels"),
    ("", ""),
]


def main():
    failed = 0
    for src, want in CASES:
        got = postprocess_spacing(src)
        if got != want:
            failed += 1
            print(f"FAIL: {src!r} -> {got!r}, want {want!r}")
    print(f"unit cases: {len(CASES) - failed}/{len(CASES)} passed")
    if len(sys.argv) > 1:
        rec = re.compile(r'text="(.*)"$')
        changed = 0
        shown = 0
        for line in open(sys.argv[1], encoding="utf-8", errors="replace"):
            m = rec.search(line.rstrip("\n"))
            if not m:
                continue
            raw = m.group(1)
            fixed = postprocess_spacing(raw)
            if fixed != raw:
                changed += 1
                if shown < 40:
                    print(f"  {raw}\n-> {fixed}")
                    shown += 1
        print(f"log preview: {changed} lines would change (showing first {shown})")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
