#!/usr/bin/env python3
"""Embed www/index.html into a C header so dashd is a single binary."""
import sys
src, dst = sys.argv[1], sys.argv[2]
data = open(src, 'rb').read()
with open(dst, 'w') as f:
    f.write('/* generated from %s, do not edit */\n' % src)
    f.write('static const char index_html[] = {\n')
    for i in range(0, len(data), 16):
        f.write('  ' + ', '.join('0x%02x' % b for b in data[i:i + 16]) + ',\n')
    f.write('};\nstatic const size_t index_html_len = %d;\n' % len(data))
