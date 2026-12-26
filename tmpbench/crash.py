# what the reports say that macOS wrote for the programs named in argv[2:], since argv[1] (a time): the thread that failed, and where the others were
import json,sys,os,glob,collections
since=float(sys.argv[1]); names=sys.argv[2:]
kinds=collections.Counter(); shown=collections.Counter()
for p in sorted(glob.glob(os.path.expanduser('~/Library/Logs/DiagnosticReports/*.ips'))):
    if os.path.getmtime(p)<since or not any(os.path.basename(p).startswith(n+'-') for n in names): continue
    t=open(p,errors='replace').read(); h,b=t.split('\n',1)
    try: j=json.loads(b)
    except Exception as e: print(p,'?',e); continue
    im=j.get('usedImages',[])
    def fr(f):
        i=im[f['imageIndex']] if f.get('imageIndex',-1) < len(im) else {}
        return '%s`%s+%s'%(i.get('name','?'),f.get('symbol','0x%x'%f.get('imageOffset',0)),f.get('symbolLocation',0))+((' (%s:%s)'%(f['sourceFile'],f.get('sourceLine'))) if 'sourceFile' in f else '')
    e=j.get('exception',{}); ft=j.get('faultingThread',0); th=j['threads'][ft]
    top=[fr(f) for f in th['frames']]
    key=(names and [n for n in names if os.path.basename(p).startswith(n+'-')][0], e.get('type'), e.get('subtype','')[:34], ' < '.join(top[:5]))
    kinds[key]+=1; shown[key]+=1
    if shown[key]>2: continue
    print('#####',os.path.basename(p),e.get('type'),e.get('signal'),e.get('subtype'),'thread',ft,'of',len(j['threads']),th.get('name',''))
    for f in top[:16]: print('   ',f)
    st=th.get('threadState',{})
    print('    pc',hex(st.get('pc',{}).get('value',0)),'lr',hex(st.get('lr',{}).get('value',0)),'sp',hex(st.get('sp',{}).get('value',0)),'far',hex(st.get('far',{}).get('value',0)))
    for i,x in enumerate(j['threads']):
        if i!=ft: print('  thread',i,' < '.join(fr(f) for f in x['frames'][:7]))
print('kinds:')
for k,n in kinds.most_common(): print(n,k)
