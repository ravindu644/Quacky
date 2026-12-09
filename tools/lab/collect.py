# SPDX-License-Identifier: GPL-3.0-or-later
# Folds qtype's verdicts (run/raw/<phone>_<run>.txt) into results.csv, one row per
# run. Rows already in the CSV are kept; a run measured again replaces its row.
import csv, os, re, sys

raw, out = sys.argv[1:]
US = {'i1': 125, 'i2': 250, 'i3': 500, 'i4': 1000}
FIELDS = ['phone', 'interval_us', 'text', 'mode', 'd_ms', 'rep', 'chars_read', 'target',
          'correct', 'elapsed_s', 'chars_per_s', 'net_wpm']

rows = {}
if os.path.exists(out):
    for r in csv.DictReader(open(out)):
        rows[tuple(r[k] for k in FIELDS[:6])] = r

for f in sorted(os.listdir(raw)):
    t = open(os.path.join(raw, f)).read()
    if 'net  WPM' not in t:
        print('no result in', f, file=sys.stderr)
        continue
    g = lambda p: re.search(p, t).group(1)
    phone, i, *p = f[:-4].split('_')
    if p[0] == 'pace':     # <phone>_i<n>_pace_d<ms>_r<n>
        cfg = dict(interval_us=US[i], text='pace', mode='plain', d_ms=p[1][1:], rep=p[2][1:])
    else:                  # <phone>_i<n>_<text>_<mode>_r<n>
        cfg = dict(interval_us=US[i], text=p[0], mode=p[1], d_ms=0, rep=p[2][1:])
    r = dict(phone=phone, **cfg, chars_read=g(r'chars read : (\d+)'), target=g(r'chars read : \d+ / (\d+)'),
             correct=g(r'correct    : (\d+)'), elapsed_s=g(r'elapsed    : ([\d.]+)'),
             chars_per_s=g(r'chars/sec  : (\d+)'), net_wpm=g(r'net  WPM   : (\d+)'))
    r = {k: str(v) for k, v in r.items()}
    rows[tuple(r[k] for k in FIELDS[:6])] = r

w = csv.DictWriter(open(out, 'w', newline=''), fieldnames=FIELDS)
w.writeheader()
w.writerows(sorted(rows.values(), key=lambda r: (r['phone'], r['text'] == 'pace', int(r['interval_us']),
                                                  r['text'], r['mode'], int(r['d_ms']), int(r['rep']))))
