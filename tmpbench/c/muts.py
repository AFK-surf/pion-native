# muts.py : each mutant of the quiet ring has to be red. Two at a time.
import os, shutil, subprocess, sys
from concurrent.futures import ThreadPoolExecutor
CORES=os.environ.get('CORES') or ','.join(map(str,sorted(os.sched_getaffinity(0))))
W=os.path.dirname(os.path.abspath(__file__)); SRC=os.path.abspath(sys.argv.pop(1))
U='pion_aio_fiber_uring.h'; F='pion_aio_fiber.h'; C='pion_aio.c'
COND='if (!r->broken && (sleeps || r->tail != r->sent || !(later || quiet))) {'
Q='  int quiet = ring_quiet(r) && !s->batches; /* what comes for a batch waits until this thread enters the kernel, and shows nowhere */\n'
M={
 'none': [],
 'no_taskrun': [(C,'(IORING_SQ_TASKRUN | IORING_SQ_CQ_OVERFLOW)','IORING_SQ_CQ_OVERFLOW')],
 'no_overflow': [(C,'(IORING_SQ_TASKRUN | IORING_SQ_CQ_OVERFLOW)','IORING_SQ_TASKRUN')],
 'always_shown': [(C,'if (p.flags & IORING_SETUP_TASKRUN_FLAG) r->shown','r->shown')],
 'flag_not_wanted': [(C,'IORING_SETUP_SINGLE_ISSUER | IORING_SETUP_DEFER_TASKRUN | IORING_SETUP_TASKRUN_FLAG,','IORING_SETUP_SINGLE_ISSUER | IORING_SETUP_DEFER_TASKRUN,')],
 'no_time_when_quiet': [(U,'  if (!s->timers) return;','  if (!s->timers || (quiet && !told && !sleeps)) return;')],
 'look_as_before': [(F,'(s->nready < TURN || s->owed <= 0)','!has_enough(s)')],
 'quiet_with_new': [(U,COND,'if (!r->broken && (sleeps || !(later || quiet))) {')],
 'owed_unasked': [(U,'  if (r->broken) ring_lost(r);\n  for','  else if (!later) s->owed = 2 * TURN;\n  if (r->broken) ring_lost(r);\n  for')],
 'never_sleeps': [(U,COND,'if (!r->broken && (r->tail != r->sent || !(later || quiet))) {')],
 'as_main': [(U,'  if (!told) wait = timer_wait(s, wait);\n  int32_t sleeps = !told && wait;\n'+Q+'  '+COND+'\n','  int32_t sleeps = 0;\n  if (!r->broken && (r->tail != r->sent || !told || !later)) {\n    if (!told) wait = timer_wait(s, wait);\n    sleeps = !told && wait;\n'),(F,'(s->nready < TURN || s->owed <= 0)','!has_enough(s)')],
 'always_asks': [(U,'!(later || quiet)','!later')],
 'no_batches': [(U,'ring_quiet(r) && !s->batches;','ring_quiet(r);')],
 'batches_stay': [(F,'  t_sched->batches--;\n','')],
}
def one(k):
    d=f'{W}/mut/{k}'; shutil.rmtree(d,ignore_errors=True); n=d+'/packages/aio/native'; os.makedirs(n)
    for f in os.listdir(SRC):
        if f.startswith('pion_aio') and f.endswith(('.c','.h')): shutil.copy(SRC+'/'+f,n)
    for f,a,b in M[k]:
        s=open(n+'/'+f).read(); assert s.count(a)==1,(k,f,s.count(a)); open(n+'/'+f,'w').write(s.replace(a,b))
    e=dict(os.environ,FLAGS='-O1 -Wno-unused-parameter -Wno-unused-variable')
    r=subprocess.run(['taskset','-c',CORES,'sh',W+'/only.sh','m_'+k,d,*os.environ.get('TESTS','test_fiber_quiet(io, old);test_fiber_looked_for(io)').split(';')],env=e,capture_output=True,text=True)
    if r.returncode: return k,'does not compile',r.stderr[-600:]
    o=[]
    for v in ('ONLY_NEW','ONLY_OLD'):
        try:
            r=subprocess.run(['taskset','-c',CORES,f'{W}/only/m_{k}.bin'],env=dict(os.environ,**{v:'1'}),capture_output=True,text=True,timeout=100)
            o.append(f"{v}: {'ok' if r.returncode==0 else 'RED '+' | '.join(r.stderr.strip().splitlines()[-3:])[:420]}")
        except subprocess.TimeoutExpired: o.append(v+': RED (hangs)')
    return (k,*o)
ks=sys.argv[1:] or list(M)
with ThreadPoolExecutor(2) as p:
    for r in p.map(one,ks): print(r[0]+'\n   '+'\n   '.join(r[1:]),flush=True)
