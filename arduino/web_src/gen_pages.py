"""Перетворює web_src/*.html на ../HomeLightBot/web_pages.h (Arduino IDE не вміє вбудовувати файли).
Запускати після зміни HTML:  python gen_pages.py"""
import os

HERE = os.path.dirname(os.path.abspath(__file__))
OUT = os.path.join(HERE, '..', 'HomeLightBot', 'web_pages.h')
PAGES = [('kAppHtml', 'app.html'), ('kLoginHtml', 'login.html')]
DELIM = 'HLBPAGE'

parts = ['// Згенеровано web_src/gen_pages.py з web_src/*.html — не редагувати вручну\n#pragma once\n']
for name, fn in PAGES:
    text = open(os.path.join(HERE, fn), encoding='utf-8').read()
    assert ')' + DELIM + '"' not in text
    parts.append(f'\n// {fn}\nstatic const char {name}[] = R"{DELIM}({text}){DELIM}";\n')

with open(OUT, 'w', encoding='utf-8', newline='\n') as f:
    f.write(''.join(parts))
print('OK:', os.path.normpath(OUT))
