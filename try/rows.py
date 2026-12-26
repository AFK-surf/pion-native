# rows.py README OUT text|gpl [SRT]: a program out of one row of the table "command line, this package" of the guide, and the lines
# of its chapter on the builds that choose one. SRT stands in place of /tmp/subs.srt.
import re,sys,os
t=open(sys.argv[1],encoding='utf-8').read(); out,which=sys.argv[2:4]
row={'text':'把字幕画在画面上','gpl':'缩小，并指定编码器和画质'}[which]
line=next(l for l in t.splitlines() if l.startswith(f'| {row} |'))
code=re.split(r'(?<!\\)\|',line)[3].strip()
lines=[p.strip().strip('`') for p in code.split('<br>')]
if len(sys.argv)>4: lines=[l.replace('/tmp/subs.srt',sys.argv[4]) for l in lines]
body='\n'.join('  '+l for l in lines)
open(os.path.join(out,'row.pion'),'w',encoding='utf-8',newline='\n').write('''import "ffmpeg"

fn go() -> Result[Unit, ffmpeg::FfmpegError] {
%s
}

pub fn main(world : World) -> Int {
  match go() {
    Ok(_) => 0
    Err(e) => {
      io_eprintln(world, "failed: " + e.message())
      1
    }
  }
}
''' % body)
b=t[t.index('\n### 带哪一份 FFmpeg'):]; m=re.search(r'```toml\n(.*?)```',b,re.S)
open(os.path.join(out,'choose.toml'),'w',encoding='utf-8',newline='\n').write('\n'+m.group(1).replace('"text"',f'"{which}"'))
