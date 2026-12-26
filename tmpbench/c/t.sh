# the tests on this kernel, and that each mutant is red
uname -r; nproc; gcc --version | head -1; cd "$(dirname "$0")"
mkdir -p t/packages/aio; cp -r ../v/quiet/aio/native t/packages/aio/
sh only.sh t t 'test_fiber_quiet(io, old)' 'test_fiber_looked_for(io)' && for i in $(seq 20); do timeout 60 only/t.bin > o 2>&1 || { echo "RED: $(tail -3 o)"; }; done; cat o
python3 muts.py t/packages/aio/native 2>&1 | cut -c1-300
