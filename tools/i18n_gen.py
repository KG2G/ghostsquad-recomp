#!/usr/bin/env python3
"""Makes runtime/src/i18n_strings.inc (the launcher's and the pause menu's translations) from tools/i18n/strings.txt,
and checks it against the texts the code shows (tools/i18n_extract.py).

strings.txt: one block per English text, blank lines between blocks:

    = The English text, as written in the C++ source (escapes: \\n \\" \\\\)
    de: Deutsch
    fr: Français
    es: Español
    it: Italiano
    ja: 日本語

Translations are written as UTF-8, with the same escapes. "all: =" instead of the five lines: the text is the same in
every language (e.g. a language's own name). Lines starting with # are comments.

Reported (and a non-zero exit with --check):
  - a text the code shows that has no block, or a block missing a language;
  - a translation whose printf specifiers (%d, %s, %%...), line breaks or leading / trailing spaces differ.
Blocks no longer used by the code are listed too (harmless; delete them).

Every new or changed setting / UI text needs its block here in the same change:  python3 tools/i18n_gen.py --check
"""
import os, re, subprocess, sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
SRC = os.path.join(ROOT, 'tools/i18n/strings.txt')
OUT = os.path.join(ROOT, 'runtime/src/i18n_strings.inc')
LANGS = ['de', 'fr', 'es', 'it', 'ja']
SPEC = re.compile(r'%[-+0#]*(?:\d+|\*)?(?:\.\d+)?(?:hh|h|ll|l|z)?[diouxXeEfgGcsp%]')


def unescape(s):
    """C escapes -> text (\\xNN bytes are UTF-8)."""
    out, i = bytearray(), 0
    while i < len(s):
        c = s[i]
        if c != '\\':
            out += c.encode('utf-8')
            i += 1
            continue
        n = s[i + 1]
        if n == 'x':
            m = re.match(r'[0-9A-Fa-f]{1,2}', s[i + 2:])
            out.append(int(m.group(0), 16))
            i += 2 + m.end()
            continue
        out += {'n': b'\n', 't': b'\t', '"': b'"', '\\': b'\\', "'": b"'"}[n]
        i += 2
    return out.decode('utf-8')


def c_literal(text):
    """Text -> a C string literal of plain ASCII (other bytes as \\x escapes, the literal split after them so a
    following hex digit isn't taken into the escape)."""
    out, after_hex = '"', False
    for b in text.encode('utf-8'):
        ch = chr(b)
        if b >= 0x80:
            out += '\\x%02X' % b
            after_hex = True
            continue
        if after_hex and ch in '0123456789abcdefABCDEF':
            out += '" "'
        after_hex = False
        out += {'\n': '\\n', '\t': '\\t', '"': '\\"', '\\': '\\\\'}.get(ch, ch)
    return out + '"'


def read_blocks():
    blocks, cur = {}, None
    for no, line in enumerate(open(SRC, encoding='utf-8').read().split('\n'), 1):
        if not line.strip() or line.startswith('#'):
            continue
        if line.startswith('= '):
            en = unescape(line[2:])
            if en in blocks:
                sys.exit(f'strings.txt:{no}: the text is there twice: {line[2:]}')
            cur = blocks[en] = {'_line': no}
            continue
        m = re.match(r'(de|fr|es|it|ja|all): (.*)$', line)
        if not m or cur is None:
            sys.exit(f'strings.txt:{no}: not "= English" nor "xx: translation": {line}')
        if m.group(1) == 'all':
            if m.group(2) != '=':
                sys.exit(f'strings.txt:{no}: "all:" takes only "=" (the same text in every language)')
            cur['_same'] = True
        else:
            cur[m.group(1)] = unescape(m.group(2))
    return blocks


def main():
    check = '--check' in sys.argv
    used = [unescape(s) for s in subprocess.run([sys.executable, os.path.join(ROOT, 'tools/i18n_extract.py')],
                                                capture_output=True, text=True, check=True).stdout.split('\n') if s]
    blocks = read_blocks() if os.path.exists(SRC) else {}
    problems = []
    for en in used:
        b = blocks.get(en)
        if b is None:
            problems.append(f'no translation: {en!r}')
            continue
        if b.get('_same'):
            continue
        for lg in LANGS:
            t = b.get(lg)
            if t is None:
                problems.append(f'strings.txt:{b["_line"]}: no {lg}: {en[:60]!r}')
                continue
            if SPEC.findall(t) != SPEC.findall(en):
                problems.append(f'strings.txt:{b["_line"]}: {lg}: printf specifiers differ: {SPEC.findall(en)} vs {SPEC.findall(t)}')
            if t.count('\n') != en.count('\n'):
                problems.append(f'strings.txt:{b["_line"]}: {lg}: {en.count(chr(10))} line breaks in English, {t.count(chr(10))} here')
            for side, a, z in (('leading', en[:len(en) - len(en.lstrip(" "))], t[:len(t) - len(t.lstrip(" "))]),
                               ('trailing', en[len(en.rstrip(" ")):], t[len(t.rstrip(" ")):])):
                if a != z:
                    problems.append(f'strings.txt:{b["_line"]}: {lg}: {side} spaces differ')
    stale = [en for en in blocks if en not in set(used)]
    font = os.path.join(ROOT, 'third_party/fonts/NotoSansJP-subset.ttf')
    try:
        from fontTools.ttLib import TTFont
        have = set(TTFont(font)['cmap'].getBestCmap()) if os.path.exists(font) else set()
        lack = sorted({c for b in blocks.values() for lg in LANGS for c in b.get(lg, '') if ord(c) > 0xFF} - {chr(u) for u in have})
        if lack:
            problems.append(f'not in the font (run tools/jp_font_gen.py): {"".join(lack)}')
    except ImportError:
        print('(fontTools missing: the font is not checked)')
    lines = ['// Made by tools/i18n_gen.py from tools/i18n/strings.txt: edit that, not this.']
    for en in used:
        b = blocks.get(en)
        if not b or b.get('_same'):
            continue
        cols = ', '.join(c_literal(b.get(lg, '')) for lg in LANGS)
        lines.append('{%s, {%s}},' % (c_literal(en), cols))
    text = '\n'.join(lines) + '\n'
    if not os.path.exists(OUT) or open(OUT, encoding='ascii').read() != text:
        open(OUT, 'w', encoding='ascii').write(text)
        print(f'wrote {os.path.relpath(OUT, ROOT)}')
    for p in problems:
        print(p)
    for en in stale:
        print(f'strings.txt:{blocks[en]["_line"]}: not used by the code any more: {en[:60]!r}')
    print(f'{len(used)} texts, {len(problems)} problems, {len(stale)} unused blocks')
    return 1 if check and problems else 0


if __name__ == '__main__':
    sys.exit(main())
