# Tasks that go on at another thread (fm) against main, where they stay (base), Zig 0.18 and zio 0.20.1.
cd "$(dirname "$0")"; mkdir -p out; ulimit -n 65536; ulimit -c 0
gcc -std=gnu11 -O2 -w -o out/load load.c -lpthread; chmod +x echo-* zecho* lib/ld*; uname -a; lscpu | grep 'Model name\|Thread\|Core'; p=26000
L="lib/ld-linux-x86-64.so.2 --library-path lib"
one() { p=$((p+1)); w=$1; n=$2; c=$3; cs=$4; cc=$5; h=$6
 case $w in
  zpin) set -- ./zecho-z20-pin zio $p $n;;
  zio) set -- ./zecho-z20-steal zio $p $n;;
  z1*) v=${w%%-*}; set -- ./zecho${v#z} ${w#z1?-} $p $n;; *) set -- $L ./echo-$w fibers tasks $p $c;; esac
 [ $h = 0 ] && unset HOT || export HOT=$h
 echo "R $r $n@$c@$cs@$h $w $(HOLD=40000 WARM=${WARM:-1200} timeout 100 out/load $p $n ${SECS:-1} $cs $cc $(echo $cc | tr , '\n' | wc -l) -- "$@" 2>out/err | tr '\n' ' ')" $(grep -h '^HOT\|^CLIENTS' out/err | tr '\n' ' '); }
for r in $(seq ${ROUNDS:-18}); do
 [ $((r%2)) = 0 ] && t=0,1:2,3 || t=0,2:1,3
 for n in 100 5000; do for k in $(printf '%s\n' fm zio zpin | shuf); do SEED=$r one $k $n 2 ${t%:*} ${t#*:} 1; done; done
done
