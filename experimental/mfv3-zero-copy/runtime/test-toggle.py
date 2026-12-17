"""Check an active CS2 session's mode transition trace."""
import sys,re
modes=[]
for line in open(sys.argv[1],errors='replace'):
    if m:=re.match(r'zc enabled=([01])',line):
        modes.append([int(m[1]),0,0,0])
    elif modes:
        if line.startswith('zc input='):
            modes[-1][1]+=1
        if m:=re.match(r'zc feedback=([12]) ns=[1-9]',line):
            # A previously submitted midpoint may already be queued for scanout.
            # Only the very first presentation can be that midpoint.
            mode=modes[-1]
            if not mode[0] and m[1]=='2':
                assert mode[2]==0 and mode[3]==0
            mode[1+int(m[1])]+=1
print('mode, inputs, originals, generated',modes)
assert [m[0] for m in modes[-2:]]==[0,1]
for enabled,n,original,generated in modes[-2:]:
    assert n>10 and original>0
    if enabled: assert generated>0
    else: assert generated<=1
stats=open(sys.argv[1].removesuffix(".log")+".stats").read()
jobs=list(map(int,re.findall(r'jobs=(\d+)',stats)))
assert jobs[1]==jobs[2] and jobs[3]>jobs[2] and 'mailbox_fault=1' not in stats
