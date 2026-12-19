# cmp.py LIST.txt OURS.out EDGE.out: print the snippets whose results differ
import sys,re
snips=[l.rstrip('\n') for l in open(sys.argv[1]) if l.strip() and not l.startswith('#')]
def res(p):
    d={}
    for l in open(p,errors='replace'):
        m=re.match(r'PROBE (\d+) (.*)',l.rstrip('\n'))
        if m: d[int(m.group(1))]=m.group(2)
    return d
a=res(sys.argv[2]); b=res(sys.argv[3]); same=0
for i,s in enumerate(snips,1):
    if a.get(i)==b.get(i): same+=1; continue
    print(f"{i:2} {s}\n     ours: {a.get(i)}\n     edge: {b.get(i)}")
print(f"same {same}/{len(snips)}")
