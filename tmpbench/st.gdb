set pagination off
set print elements 40
python
import gdb
def walk():
    for th in gdb.selected_inferior().threads():
        th.switch()
        try: s=gdb.parse_and_eval("t_sched")
        except gdb.error as e: print(th.num,e); continue
        if int(s)==0: continue
        print("== thread",th.num,"sched",hex(int(s)),"posted",s['posted'],"told",s['told'],"ready",s['ready'],"nready",s['nready'],"busy",s['busy'],"asleep",s['asleep'],"cur",s['cur'],"give",s['lap']['give'])
        f=s['here']; n=0
        while int(f) and n<60:
            t=f['of']; n+=1
            c=t['cancel'] if int(t) else '-'
            print("  f",f,"tid",f['tid'],"as",f['as'],"in_ring",f['in_ring'],"queued",f['queued'],"roams",f['roams'],"moves",f['moves'],"stays",f['stays'],"cancel",c,"g",f['g'],"on",f['on'],"parked",f['parked'] if 'parked' in [x.name for x in f.type.target().fields()] else '')
            f=f['behind']
walk()
end
