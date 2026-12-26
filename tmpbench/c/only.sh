# only.sh NAME TREE FUNCTIONS... : builds the suite of TREE with a `main` that runs these alone, at -O2 (FLAGS adds to that)
set -eu; W=$(cd "$(dirname "$0")" && pwd); n=$1 t=$2; shift 2
d=$W/only/$n; mkdir -p $d; cp $t/packages/aio/native/pion_aio*.[ch] $d/
python3 -I - $d "$@" <<'PY'
import sys,re
d=sys.argv[1]; f=sys.argv[2:]
s=open(d+'/pion_aio_test.c').read()
a=s.index('int main(int argc')
body='''int main(void) {
  setvbuf(stdout, NULL, _IOLBF, 0);
  pthread_t watcher;
  CHECK(!pthread_create(&watcher, NULL, watch_over, NULL));
  pion_aio_test_skip_slots(65530);
  snprintf(g_path, sizeof g_path, "/tmp/pion_aio_test_XXXXXX");
  int tmp = mkstemp(g_path);
  CHECK(tmp >= 0 && !close(tmp));
  g_name = "only"; g_mode = PION_AIO_FIBERS;
  for (int old = 0; old < 2; old++) {
  if (getenv("ONLY_OLD") && !old) continue;
  if (getenv("ONLY_NEW") && old) continue;
  pion_aio_test_old_ring(old);
  int64_t io = pion_aio_open(PION_AIO_FIBERS, 1000);
  CHECK(io > 0);
  (void)io;
%s
  IS(pion_aio_shutdown(io), 0);
  printf("old %%d: ok\\n", old);
  }
  remove(g_path);
  return 0;
}
''' % '\n'.join('  { int64_t t = now_us(); RUN(%s); printf("  %s: %%d ms\\n", (int)((now_us() - t) / 1000)); }' % (x, x.replace('"','')) for x in f)
open(d+'/pion_aio_test.c','w').write(s[:a]+body)
PY
cd $d; gcc -std=c11 -O2 -Wall -Wextra -Wno-unused-function ${FLAGS:-} -DPION_AIO_TESTING -DPION_AIO_BUILT_o2 pion_aio.c pion_aio_test.c -o ../$n.bin -lm -lpthread
