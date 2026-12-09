# SPDX-License-Identifier: GPL-3.0-or-later
# The poster's figures from results.csv: medians, share of the poll's ceiling, keys
# per poll and the pacing error. The poster is the A16's; other phones stay in the CSV.
import csv, json, sys, statistics as st
rows = [r for r in csv.DictReader(open(sys.argv[1])) if r['phone'] == 'a16']
assert all(r['correct'] == r['target'] for r in rows), 'a run lost or garbled characters'
def med(**k):
    v = [r for r in rows if all(str(r[a]) == str(b) for a, b in k.items())]
    return v, st.median(int(r['net_wpm']) for r in v)
out = {'runs': len(rows), 'intervals': []}
for us in (125, 250, 500, 1000):
    polls = 1e6 / us
    d = {'us': us, 'ceiling': int(polls * 6 * 60 / 5)}   # six keys per report, 5 chars per word
    for p in ('real', 'best'):
        for m in ('plain', 'fast', 'ultra'):
            v, w = med(interval_us=us, text=p, mode=m, d_ms=0)
            assert len(v) == 3, (us, p, m)
            d[f'{p}_{m}'] = int(w)
            # characters each USB poll carried, the unit that cancels the interval out
            d[f'{p}_{m}_per_poll'] = round(st.median(int(r['chars_per_s']) for r in v) / polls, 2)
    d['pct'] = round(d['best_ultra'] / d['ceiling'] * 100, 1)
    out['intervals'].append(d)
out['pacing'] = []
for dms in (5, 20, 50, 100):
    v = [r for r in rows if r['text'] == 'pace' and r['d_ms'] == str(dms)]
    chars = int(v[0]['target'])
    pred = (chars - 1) * dms                 # one tick per key, the first one immediate
    err = [float(r['elapsed_s']) * 1000 - pred for r in v]
    out['pacing'].append({'d': dms, 'chars': chars, 'predicted_ms': pred, 'worst_ms': round(max(abs(e) for e in err), 1),
                          'net_wpm': int(st.median(int(r['net_wpm']) for r in v))})
print(json.dumps(out, indent=1))
