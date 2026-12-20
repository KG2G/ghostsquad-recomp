#!/usr/bin/env python3
"""Lists the English texts the launcher and the pause menu show (one per line, as written in the C++ source:
escapes kept): every TR("...") / TRN("...") in runtime/src and games/, and the settings table's sections, labels,
help texts and choice names (runtime/src/settings.cpp, kOptions).

Used by tools/i18n_gen.py (texts without a translation); run it alone to see the list:  python3 tools/i18n_extract.py
"""
import os, re, sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
LIT = r'"((?:[^"\\]|\\.)*)"'
# TR( / TRN( followed by one or more adjacent string literals (C joins them).
CALL = re.compile(r'\bTRN?\(\s*((?:' + LIT + r'\s*)+)\)')


def strip_comments(src):
    out, i, n = [], 0, len(src)
    while i < n:
        c = src[i]
        if c == '"' or c == "'":
            j = i + 1
            while j < n and src[j] != c:
                j += 2 if src[j] == '\\' else 1
            out.append(src[i:j + 1])
            i = j + 1
        elif src.startswith('//', i):
            j = src.find('\n', i)
            i = n if j < 0 else j
        elif src.startswith('/*', i):
            j = src.find('*/', i + 2)
            i = n if j < 0 else j + 2
        else:
            out.append(c)
            i += 1
    return ''.join(out)


def joined(literals):
    return ''.join(re.findall(LIT, literals))


def calls():
    found = []
    for base in ('runtime/src', 'games'):
        for dp, _, fs in os.walk(os.path.join(ROOT, base)):
            for f in sorted(fs):
                if not f.endswith(('.cpp', '.h')) or f == 'i18n.h':
                    continue
                src = strip_comments(open(os.path.join(dp, f), encoding='utf-8').read())
                found += [joined(m.group(1)) for m in CALL.finditer(src)]
    return found


def tokens(src):
    """The kOptions table as tokens: '{', '}', ',', strings (adjacent literals joined), and other words."""
    i, n, out = 0, len(src), []
    while i < n:
        c = src[i]
        if c.isspace():
            i += 1
        elif c in '{},':
            out.append(c)
            i += 1
        elif c == '"':
            s = ''
            while i < n and src[i] == '"':
                m = re.match(LIT, src[i:])
                s += m.group(1)
                i += m.end()
                while i < n and src[i].isspace():
                    i += 1
            out.append(('s', s))
        elif c == '#':  # a preprocessor line (#ifdef): skipped, both branches are read
            j = src.find('\n', i)
            i = n if j < 0 else j
        else:
            j = i
            while j < n and not src[j].isspace() and src[j] not in '{},"':
                j += 1
            out.append(('w', src[i:j]))
            i = j
    return out


def options():
    src = strip_comments(open(os.path.join(ROOT, 'runtime/src/settings.cpp'), encoding='utf-8').read())
    start = src.index('kOptions = {') + len('kOptions = ')
    depth, end = 0, start
    for end in range(start, len(src)):
        depth += src[end] == '{'
        depth -= src[end] == '}'
        if depth == 0:
            break
    toks = tokens(src[start + 1:end])
    found, i = [], 0
    while i < len(toks):
        if toks[i] != '{':
            i += 1
            continue
        # One option: {key, env, section, label, help, {{value, label}, ...}, default}
        fields, j, depth, cur = [], i + 1, 1, []
        while depth:
            t = toks[j]
            if t == '{':
                depth += 1
                cur.append(t)
            elif t == '}':
                depth -= 1
                if depth:
                    cur.append(t)
            elif t == ',' and depth == 1:
                fields.append(cur)
                cur = []
            else:
                cur.append(t)
            j += 1
        fields.append(cur)
        i = j
        if len(fields) < 7:
            continue
        for k in (2, 3, 4):  # section, label, help
            for t in fields[k]:
                if isinstance(t, tuple) and t[0] == 's':
                    found.append(t[1])
        # choices: {"value", "label"} pairs -- the second string of each
        choice = []
        for t in fields[5]:
            if t == '{':
                choice = []
            elif isinstance(t, tuple) and t[0] == 's':
                choice.append(t[1])
                if len(choice) == 2:
                    found.append(choice[1])
    return found


def main():
    seen, out = set(), []
    for s in options() + calls():
        if s and s not in seen and re.search('[A-Za-z]', s):
            seen.add(s)
            out.append(s)
    sys.stdout.write(''.join(s + '\n' for s in out))


if __name__ == '__main__':
    main()
