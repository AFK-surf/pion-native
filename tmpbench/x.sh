T=$1; grep -m1 "model name" /proc/cpuinfo; uname -r
old=; ldd --version | grep -q "2.3[5]" && old=1
at() { [ $old ] && echo $T/pion/$1/here/$2 || echo $T/pion/$1/$2; }
if [ $old ]; then L=$T/pionlib; sudo apt-get update -qq; sudo apt-get install -y -qq patchelf >/dev/null; for d in $T/pion/*; do mkdir -p $d/here; for g in $d/*; do [ -f $g ] && { cp $g $d/here/; patchelf --set-interpreter $L/ld-linux-x86-64.so.2 --set-rpath $L $d/here/$(basename $g); }; done; done; fi
V=$(ls $T/pion)
one() { "$@" | grep -oE "[0-9.]+ms" | head -1; }
end=$((SECONDS+95))
for i in $(seq 15); do [ $SECONDS -lt $end ] || break
 for v in $V; do W=$(at $v worker_pool) Q=$(at $v queue_ping_pong)
  for c in "in 1000 1 1000" "out 1 1000 1000" "in10 1000 1 10" "out10 1 1000 10"; do set -- $c; echo "R $v $1 $(one taskset -c 1 $W --st --work=0 --num-producers=$2 --num-consumers=$3 --num-items=$4)"; done
  echo "R $v pair $(one taskset -c 1 $Q --st --pairs=1)"; echo "R $v pairs $(one taskset -c 1 $Q --st --pairs=100)"
  echo "R $v pair-mt $(one $Q --mt --pairs=1)"; echo "R $v pairs-mt $(one $Q --mt --pairs=100)"
  echo "R $v in-mt $(one $W --mt --work=0 --num-producers=1000 --num-consumers=1 --num-items=1000)"; echo "R $v out-mt $(one $W --mt --work=0 --num-producers=1 --num-consumers=1000 --num-items=1000)"
 done
 for v in main starts both; do $(at $v thr) | while read a b; do echo "R $v thr-$a $b"; done; done
done
