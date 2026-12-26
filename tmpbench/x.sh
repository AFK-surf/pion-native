T=$1; grep -m1 "model name" /proc/cpuinfo; uname -r
old=; ldd --version | grep -q "2.3[5]" && old=1
at() { [ $old ] && echo $T/pion/$1/here/$2 || echo $T/pion/$1/$2; }
sudo apt-get update -qq; sudo apt-get install -y -qq patchelf strace >/dev/null
if [ $old ]; then L=$T/pionlib; for d in $T/pion/*; do mkdir -p $d/here; for g in $d/*; do [ -f $g ] && { cp $g $d/here/; patchelf --set-interpreter $L/ld-linux-x86-64.so.2 --set-rpath $L $d/here/$(basename $g); }; done; done; fi
V=$(ls $T/pion); end=$((SECONDS+80))
for i in $(seq 40); do [ $SECONDS -lt $end ] || break; for v in $V; do $(at $v thr) | while read a b; do echo "R $v thr-$a $b"; done; done; done
for v in $V; do echo "== $v"; strace -f -c -e trace=futex $(at $v thr) 2>&1 | grep -E "futex|to" ; done
