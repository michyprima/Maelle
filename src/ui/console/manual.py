#!/usr/bin/env python3
# Copyright 2026 michyprima
#
# This file is part of Maelle.
#
# Maelle is free software: you can redistribute it and/or modify it under the terms of the GNU General Public License
# as published by the Free Software Foundation, either version 3 of the License, or (at your option) any later version.
#
# Maelle is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the implied warranty
# of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the GNU General Public License for more details.
#
# You should have received a copy of the GNU General Public License along with Maelle. If not, see
# <https://www.gnu.org/licenses/>.

# Builds the manual into the app: turns the wiki's Markdown into the simple marked-up text manual_view.cpp draws,
# packed into a C++ table. Only the usage manual is built in: the hardware notes, the sidebar's last section, stay
# online. Without a wiki copy, the manual is one page saying where to read it online.
# Usage: manual.py <wiki folder> <output .cpp>; the output is only rewritten when it changes, so builds don't redo it.
#
# Each page is lines, each starting with what it is:
#   1/2/3<anchor>\t<text>   heading           P<text>    paragraph       N<text>   note
#   L<depth><marker>\t<text> list item        T<cells>   table header    R<cells>  table row (cells split by \t)
#   C<text>                 code line          -          rule
# Inside text, \1...\2 is bold, \3...\4 is code and \5<target>\7<label>\6 a link, whose target is <page>#<anchor> for
# pages in the manual or an address for the web. A page's links are also listed apart, one per line as
# <target>\t<label>.
import os, re, subprocess, sys

WIKI_URL = 'github.com/michyprima/Maelle/wiki'
HARDWARE_NOTES = 'Hardware-Notes'
LIST_ITEM = re.compile(r'(\s*)([-*]|\d+\.) (.*)')
BLOCK_START = re.compile(r'(#{1,6} |\||```|>|<|---$|\s*([-*]|\d+\.) )')
BOLD, UNBOLD, CODE, UNCODE, LINK, UNLINK, LABEL = '\1', '\2', '\3', '\4', '\5', '\6', '\7'

left_out = set() # Pages not built in, whose links are kept as plain text
links = [] # The links of the page being converted

def add_link(target, label):
    plain = re.sub('[\1-\7]', '', label)
    if (target, plain) not in links:
        links.append((target, plain))

def inline(text):
    # Code spans first, kept away from the other rules
    codes = []
    def keep(m):
        codes.append(CODE + m.group(1) + UNCODE)
        return '\0%d\0' % (len(codes) - 1)
    text = re.sub(r'`([^`]+)`', keep, text)

    # Links to pages in the manual and to the web are listed for the page; images are left as their text
    def link(m):
        label, target = m.group(1), m.group(2)
        if re.match(r'[a-z]+:', target):
            target = re.sub(r'^https?://', '', target).rstrip('/')
        else:
            name, _, anchor = target.partition('#')
            if name in left_out:
                return label
            target = (name or current) + ('#' + anchor if anchor else '')
        add_link(target, label)
        return LINK + target + LABEL + label + UNLINK
    text = re.sub(r'!\[([^\]]*)\]\(([^)]+)\)', r'\1', text)
    text = re.sub(r'\[([^\]]+)\]\(([^)\s]+)\)', link, text)
    text = re.sub(r'\*\*(.+?)\*\*', BOLD + r'\1' + UNBOLD, text)
    text = re.sub(r'(?<![\w*])\*(?!\s)(.+?)(?<!\s)\*(?![\w*])', r'\1', text)
    text = re.sub(r'(?<!\w)_(?!\s)(.+?)(?<!\s)_(?!\w)', r'\1', text)
    return re.sub(r'\0(\d+)\0', lambda m: codes[int(m.group(1))], text)

def anchor(text):
    # GitHub's heading anchors: lowercase, punctuation dropped, spaces as dashes
    return re.sub(r'[^\w\- ]', '', text).strip().lower().replace(' ', '-')

def convert_list(lines, i, out):
    # A list, nested by indent; continuation lines join their item
    items = []
    while i < len(lines) and lines[i].strip() and (LIST_ITEM.match(lines[i]) or lines[i].startswith(' ')):
        m = LIST_ITEM.match(lines[i])
        if m:
            items.append([len(m.group(1)), m.group(2), m.group(3)])
        elif items:
            items[-1][2] += ' ' + lines[i].strip()
        i += 1
    indents = sorted(set(item[0] for item in items))
    for indent, marker, text in items:
        depth = min(indents.index(indent), 9)
        out.append('L%d%s\t%s' % (depth, '•' if marker in '-*' else marker, inline(text)))
    return i

def convert(md):
    lines = md.split('\n')
    out, i = [], 0
    while i < len(lines):
        line = lines[i]
        if line.startswith('```'):
            j = i + 1
            while j < len(lines) and not lines[j].startswith('```'):
                out.append('C' + lines[j])
                j += 1
            i = j + 1
        elif line.strip() == '---':
            out.append('-')
            i += 1
        elif line.startswith('<'):
            # Raw HTML is only the Home page's picture
            i += 1
        elif line.startswith('>'):
            # GitHub notes, except the ones saying the wiki is ahead of releases: the built-in copy is current
            text = []
            while i < len(lines) and lines[i].startswith('>'):
                part = lines[i][1:].strip()
                if not re.match(r'\[!\w+\]$', part):
                    text.append(part)
                i += 1
            text = ' '.join(text)
            if 'latest development version' not in text:
                out.append('N' + inline(text))
        elif re.match(r'#{1,6} ', line):
            level = len(line) - len(line.lstrip('#'))
            text = line[level:].strip()
            out.append('%d%s\t%s' % (min(level, 3), anchor(text), inline(text)))
            i += 1
        elif line.startswith('|'):
            rows = []
            while i < len(lines) and lines[i].startswith('|'):
                rows.append([c.strip() for c in lines[i].strip().strip('|').split('|')])
                i += 1
            out.append('T' + '\t'.join(inline(c) for c in rows[0]))
            out += ['R' + '\t'.join(inline(c) for c in row) for row in rows[2:]]
        elif LIST_ITEM.match(line):
            i = convert_list(lines, i, out)
        elif not line.strip():
            i += 1
        else:
            para = []
            while i < len(lines) and lines[i].strip() and not BLOCK_START.match(lines[i]):
                para.append(lines[i].strip())
                i += 1
            out.append('P' + inline(' '.join(para)))
    return '\n'.join(out)

def without_section(md, title):
    # Drop a level-2 section, up to the next heading or rule
    out, skipping = [], False
    for line in md.split('\n'):
        if line.startswith('## '):
            skipping = line[3:].strip() == title
        elif line.startswith('#') or line.strip() == '---':
            skipping = False
        if not skipping:
            out.append(line)
    return '\n'.join(out)

def build(wiki):
    # The hardware notes are their own page and the ones the sidebar lists after it
    global current
    side = open(os.path.join(wiki, '_Sidebar.md'), encoding='utf-8').read()
    head, _, tail = side.partition('**[Hardware notes](%s)**' % HARDWARE_NOTES)
    left_out.add(HARDWARE_NOTES)
    left_out.update(re.findall(r'\]\(([^)#\s]+)', tail))

    # The contents follow the sidebar: bold lines are sections, or the home page when they're a link
    contents = []
    for line in head.split('\n'):
        m = re.match(r'\*\*\[([^\]]+)\]\(([^)]+)\)\*\*', line) or re.match(r'\s*- \[([^\]]+)\]\(([^)]+)\)', line)
        if m:
            contents.append('%s\t%s' % (m.group(2), m.group(1)))
        elif re.match(r'\*\*(.+)\*\*$', line.strip()):
            contents.append('\t' + line.strip().strip('*'))

    pages = {}
    for f in sorted(os.listdir(wiki)):
        if not f.endswith('.md') or f.startswith('_') or f[:-3] in left_out:
            continue
        current = f[:-3]
        md = open(os.path.join(wiki, f), encoding='utf-8').read()
        if current == 'Home':
            # Saying what the page is and that it's built into Maelle is only for the online copy
            md = without_section(md, 'Hardware notes')
            md = re.sub(r'\s*This is its manual\.', '', md)
            md = re.sub(r'\s*The manual is also built into Maelle:[^\n]*?\.', '', md)
        links.clear()
        text = convert(md)
        pages[current] = (text, '\n'.join('%s\t%s' % link for link in links))
    return pages, '\n'.join(contents)

def c_string(text):
    # Octal escapes for anything that isn't plain printable ASCII, which can't run into the next character
    out = []
    for b in text.encode('utf-8'):
        c = chr(b)
        out.append(c if 0x20 <= b < 0x7F and c not in '"\\?' else '\\%03o' % b)
    # Lines are split between characters, never inside an escape
    chunks, line = [], ''
    for c in out:
        if len(line) + len(c) > 112:
            chunks.append(line)
            line = ''
        line += c
    chunks.append(line)
    return '\n'.join('    "%s"' % chunk for chunk in chunks)

def main():
    wiki, out = sys.argv[1], sys.argv[2]
    version = 'not included'
    if os.path.exists(os.path.join(wiki, 'Home.md')) and os.path.exists(os.path.join(wiki, '_Sidebar.md')):
        pages, contents = build(wiki)
        try:
            version = 'wiki ' + subprocess.check_output(['git', '-C', wiki, 'rev-parse', '--short', 'HEAD'],
                stderr=subprocess.DEVNULL, text=True).strip()
        except (OSError, subprocess.CalledProcessError):
            version = 'wiki'
    else:
        print('manual.py: no wiki at %s, building without the manual' % wiki, file=sys.stderr)
        pages = {'Home': ('PThis build doesn\'t include the manual. Read it at %s.' % WIKI_URL, '')}
        contents = 'Home\tMaelle manual'

    lines = ['// Generated by manual.py from the Maelle wiki; not edited by hand', '#include "manual_view.h"', '',
        'const char manualVersion[] = "%s";' % version, 'const char manualContents[] =', c_string(contents) + ';',
        'const ManualPage manualPages[] = {']
    for name in sorted(pages):
        text, page_links = pages[name]
        lines += ['{ "%s",' % name, c_string(text) + ',', c_string(page_links) + ' },']
    lines += ['};', 'const int manualPageCount = %d;' % len(pages), '']
    text = '\n'.join(lines)

    if not os.path.exists(out) or open(out, encoding='utf-8').read() != text:
        os.makedirs(os.path.dirname(os.path.abspath(out)), exist_ok=True)
        open(out, 'w', encoding='utf-8').write(text)
    print('manual.py: %d pages, %s' % (len(pages), version))

main()
