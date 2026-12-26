cd "$(dirname "$0")"; gcc -O2 -w most.c -o most || exit 1; ulimit -n $(ulimit -Hn); L="./lib/ld-linux-x86-64.so.2 --library-path ./lib"
echo "$(uname -r) max_map_count $(cat /proc/sys/vm/max_map_count) descriptors $(ulimit -n) $(free -g | awk 'NR==2{print $7" GB free"}')"; sudo sysctl -q net.netfilter.nf_conntrack_max=2000000; p=$((21000 + $$ % 5000))
one() { w=$1 n=$2; p=$((p+1))
  (case $w in zio) exec ./zecho-z20-steal zio $p $n;; ours) exec $L ./em fibers tasks $p;; old) exec $L ./eb fibers tasks $p;; esac) > srv.$w.$n 2>&1 & s=$!
  sleep 1; echo "$w $n; fresh $(grep VmRSS /proc/$s/status) $(grep VmPTE /proc/$s/status)"; ./most $p $s $n; echo "  $(grep VmRSS /proc/$s/status) $(grep VmPTE /proc/$s/status) mappings $(wc -l < /proc/$s/maps)"; kill $s; wait $s 2>/dev/null; echo "  said: $(sort srv.$w.$n | uniq -c | sort -rn | head -3 | cut -c1-200)"; sleep 1; }
for r in 1 2 3; do for n in 50000 100000; do one zio $n; one ours $n; done; done; one old 1000; one ours 1000
sudo sysctl -w vm.max_map_count=65530; one ours 50000; one zio 50000
