# fmuts.py TREE [names]: mutants of the fix; every one has to be red
import os, shutil, subprocess, sys
from concurrent.futures import ThreadPoolExecutor
W=os.path.dirname(os.path.abspath(__file__)); T=os.path.abspath(sys.argv.pop(1))
F='pion_aio_fiber.h'; A='(s->nready < TURN || s->owed <= 0)'
M={'none':[], 'as_main':[(F,A,'!has_enough(s)')], 'never_with_many':[(F,A,A.replace(' || s->owed <= 0',''))], 'only_owed':[(F,A,A.replace('s->nready < TURN || ',''))],'no_look':[(F,A,'s->nready > 1000000')]}
def one(k):
    d=f'{W}/mut/{k}'; shutil.rmtree(d,ignore_errors=True); n=d+'/packages/aio/native'; os.makedirs(n)
    for f in os.listdir(T+'/packages/aio/native'):
        if f.startswith('pion_aio') and f.endswith(('.c','.h')): shutil.copy(T+'/packages/aio/native/'+f,n)
    for f,a,b in M[k]:
        s=open(n+'/'+f).read(); assert s.count(a)==1,(k,f,s.count(a)); open(n+'/'+f,'w').write(s.replace(a,b))
    r=subprocess.run(['sh',W+'/only.sh',f'f_{k}',d,'test_fiber_looked_for(io)'],env=dict(os.environ,FLAGS='-O1 -Wno-unused-parameter -Wno-unused-variable'),capture_output=True,text=True)
    if r.returncode: return k,'does not compile',r.stderr[-600:]
    o=[]
    for v in ('ONLY_NEW','ONLY_OLD'):
        try:
            r=subprocess.run([f'{W}/only/f_{k}.bin'],env=dict(os.environ,**{v:'1'}),capture_output=True,text=True,timeout=100)
            o.append(f"{v}: {'ok' if r.returncode==0 else 'RED '+' | '.join(r.stderr.strip().splitlines()[-3:])[:300]}")
        except subprocess.TimeoutExpired: o.append(v+': RED (hangs)')
    return (k,*o)
with ThreadPoolExecutor(2) as p:
    for r in p.map(one,sys.argv[1:] or list(M)): print(r[0]+'\n   '+'\n   '.join(r[1:]),flush=True)
