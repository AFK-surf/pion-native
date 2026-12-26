# Git Bash on a runner of GitHub; $1: the machine's number
cd "$(dirname "$0")"; [ -n "${1:-}" ] || exit 1
gcc --version | head -1; clang --version | head -2; powershell -c "(Get-CimInstance Win32_Processor).Name; [Environment]::OSVersion.VersionString; (Get-CimInstance Win32_OperatingSystem).Caption"
L="-lws2_32 -lpsapi"; A=$(uname -m); A=${PROCESSOR_IDENTIFIER%% *}; echo "$A $PROCESSOR_IDENTIFIER"
case $A in ARM*) ;; *) gcc -std=gnu11 -O2 -Wall -Wextra -o wf.exe wf.c -static $L || exit 1;; esac
clang -std=gnu11 -O2 -g -gcodeview -fno-omit-frame-pointer -Wall -Wextra -o wfc.exe wf.c $L || exit 1
[ -e wf.exe ] || cp wfc.exe wf.exe
for r in 1 2 3; do for h in sys sysnf own; do for n in 2 100 5000; do ./wf.exe switch $h $n; done; ./wf.exe make $h; done; done
for kb in 0 16; do for h in sys sysnf own thread; do ./wf.exe mem $h $kb; done; done
echo "#### clang"; for h in sys sysnf own; do ./wfc.exe switch $h 2; ./wfc.exe mem $h 0; done
for h in sys own; do for k in - h w wh; do ./wf.exe deep $h $k > o 2>&1; echo "deep $h $k: exit $?: $(cat o)"; done; done
D="/c/Program Files (x86)/Windows Kits/10/Debuggers/$([[ $A == ARM* ]] && echo arm64 || echo x64)/cdb.exe"; ls "$D"
K='HKLM\SOFTWARE\Microsoft\Windows\Windows Error Reporting\LocalDumps'; W=$(cygpath -w "$PWD")
MSYS_NO_PATHCONV=1 reg add "$K" /f /v DumpFolder /t REG_EXPAND_SZ /d "$W\\dumps"; MSYS_NO_PATHCONV=1 reg add "$K" /f /v DumpType /t REG_DWORD /d 1
for h in sys own; do
  rm -rf dumps; mkdir dumps
  ./wfc.exe crash $h - err; echo "crash $h: exit $?"; sleep 4; ls dumps
  for f in dumps/*.dmp; do [ -e "$f" ] && MSYS_NO_PATHCONV=1 timeout 100 "$D" -y "$W" -z "$(cygpath -w "$f")" -c '.ecxr;k;~*k;q' 2>&1 | grep -v '^NatVis\|^\*' | tail -40; done
  rm -rf dumps; mkdir dumps
  ./wfc.exe deep $h - err; echo "deep $h: exit $?"; sleep 4; ls dumps
  for f in dumps/*.dmp; do [ -e "$f" ] && MSYS_NO_PATHCONV=1 timeout 100 "$D" -y "$W" -z "$(cygpath -w "$f")" -c '.ecxr;k 6;q' 2>&1 | tail -12; done
done
echo "#### shadow stacks"; clang -std=gnu11 -O2 -o wfs.exe wf.c $L -Wl,-cetcompat && for h in sys own; do ./wfs.exe shadow $h; echo "exit $?"; done
p=20000
for r in 1 2 3 4 5; do for n in 100 5000; do for h in $(shuf -e sys sysnf own thread); do p=$((p+1)); timeout 60 ./wf.exe echo $h $n $p || echo "echo $h $n: FAILED $?"; done; done; done
exit 0
