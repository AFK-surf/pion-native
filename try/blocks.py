# blocks.py README OUT: the code of the first chapter, as it stands there, into files
import re,sys,os
t=open(sys.argv[1],encoding='utf-8').read()
t=t[t.index('\n## 从这里开始'):]; t=t[:t.index('\n## ',5)]
out=sys.argv[2]; os.makedirs(out,exist_ok=True)
seen={}
for m in re.finditer(r'^( *)```(\w+)\n(.*?)^ *```',t,re.S|re.M):
    ind,lang,code=m.groups(); code=''.join(l[len(ind):] if l.startswith(ind) else l for l in code.splitlines(True))
    n=seen.get(lang,0); seen[lang]=n+1
    open(os.path.join(out,f'{lang}{n}'),'w',encoding='utf-8',newline='\n').write(code)
m=re.search(r"运行：`([^`]*)`",t); run=m.group(1) if m else ""; open(os.path.join(out,"run"),"w",newline="\n").write(run+"\n")
print(seen,run)
