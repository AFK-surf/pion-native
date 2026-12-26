# win.sh: Windows Server 2022 without any xz: a program that says nothing of FFmpeg, built by pionc as it was published on three days, then run
# beside the compiler, with Windows alone in the PATH, and with what it lacked there
set -u; date -u +%T; powershell -NoProfile -Command "(Get-CimInstance Win32_OperatingSystem).Caption"; /c/Windows/System32/tar.exe --version; type -a xz tar gzip 2>&1 | head
type -a cc gcc clang 2>&1 | head -8; gcc --version | head -1; G=$(dirname "$(command -v gcc)"); ls "$G"/libwinpthread* "$G"/libgcc_s* "$G"/../lib/libwinpthread*
sed -i '/link.dep/,$d' try/app/pion.toml; cat try/app/pion.toml
mkdir -p w/hello/src && printf '[package]\nname = "hello"\nversion = "0.1.0"\n' >w/hello/pion.toml && printf 'pub fn main(world : World) -> Unit {\n  io_println(world, "hello")\n}\n' >w/hello/src/main.pion
needs() { objdump -p "$1" | tr -d '\r' | sed -n 's/^.*DLL Name: //p' | sort | tr '\n' ' '; }
start() { # NAME PATH TEXT: whether the program there runs and says TEXT
  (cd "$d/out" && WORK=$(cygpath -m "$PWD") FONTS=C:/Windows/Fonts FONT_NAME=Arial PATH=$2 ./app.exe) >"$d/run.log" 2>&1; c=$?; echo "$1: rc $c"; head -3 "$d/run.log"; [ $c = 0 ] && grep -q "$3" "$d/run.log"; }
walk() { # NAME APP COMMIT SHA-256 of its Windows build ('-': only shown) FLAGS for the linker
  s=$3 h=$4 d=w/$1; mkdir -p "$d"; curl -sfSL --retry 5 -o "$d/p.zip" "https://github.com/AFK-surf/pion/releases/download/ci-toolchains-$(echo "$s" | cut -c1)/pion-$s-windows-x86_64.zip" || return 1
  [ "$h" = - ] && sha256sum "$d/p.zip" || echo "$h  $d/p.zip" | sha256sum -c || return 1
  /c/Windows/System32/tar.exe -xf "$d/p.zip" -C "$d" && mv "$d"/pion-0* "$d/pion"; cp -r "$2" "$d/app"; sed -i 's#"../../packages/ffmpeg"#"../../../packages/ffmpeg"#' "$d/app/pion.toml"
  [ -z "${5:-}" ] || printf '\n[link.windows]\nflags = [%s]\n' "$5" >>"$d/app/pion.toml"
  t=$(date +%s); PION_CACHE_DIR=$(cygpath -m "$PWD/$d/cache") timeout -k 2 130 "$d/pion/bin/pionc.exe" build --release "$d/app" -o "$d/out/app.exe" >"$d/build.log" 2>&1; c=$?
  echo "== $1, pionc of $s: build rc $c in $(( $(date +%s) - t )) s"; [ $c = 0 ] || { tail -c 900 "$d/build.log"; return 1; }
  echo "needs: $(needs "$d/out/app.exe")"; "$d/pion/bin/pionc.exe" diag deps "$d/out/app.exe" --allow-system 2>&1 | head -c 700; echo; [ "$2" = w/hello ] && w=hello || w='^FFmpeg 9.0.3, LGPL'; ok=0
  start "beside the compiler" "$G:/c/Windows/System32" "$w" || ok=1
  start "Windows alone" /c/Windows/System32 "$w" && return $ok; [ -z "${5:-}" ] || return 1
  for l in libwinpthread-1.dll libgcc_s_seh-1.dll; do needs "$d/out/app.exe" | grep -q $l && cp "$G/$l" "$d/out/" && echo "$l put beside it"; done; start "Windows alone, with that" /c/Windows/System32 "$w" || ok=1; return $ok; }
bad=0; all=; while read -r n a s h f; do (walk "$n" "$a" "$s" "$h" "$f" >"$n.txt" 2>&1; echo "$?" >"$n.rc") & all="$all $n"; done <<'P'
first try/app 3c71b979a1c61bdebccc282a2aa03abaa75dc15b -
second try/app cdb67f0a341e189b20d0e55d9bb7cae9140f30ed 7eab53a8c5992511702fb7fb3a1157288ce90d2109e7ecd7043fd37911777c2c
third try/app 49efd6b81f94b2ae7091bfcd0fce556336b93c78 -
hello w/hello cdb67f0a341e189b20d0e55d9bb7cae9140f30ed 7eab53a8c5992511702fb7fb3a1157288ce90d2109e7ecd7043fd37911777c2c
static-a try/app cdb67f0a341e189b20d0e55d9bb7cae9140f30ed 7eab53a8c5992511702fb7fb3a1157288ce90d2109e7ecd7043fd37911777c2c "-lgcc", "-l:libwinpthread.a"
static-b try/app cdb67f0a341e189b20d0e55d9bb7cae9140f30ed 7eab53a8c5992511702fb7fb3a1157288ce90d2109e7ecd7043fd37911777c2c "-Wl,-Bstatic", "-lgcc", "-lwinpthread", "-Wl,-Bdynamic"
P
wait; for s in $all; do cat "$s.txt"; [ "$(cat "$s.rc")" = 0 ] || { echo "FAILED: $s"; bad=1; }; done; date -u +%T; [ $bad = 0 ] && echo "ALL OK without xz"; exit $bad
