echo "PROBE $(uname -r)"; gcc -o ring ring.c && ./ring
python3 -m http.server 8099 >/dev/null 2>&1 &
git clone -q https://github.com/http-arena/HttpArena a; cd a; git checkout -q cc45c09a
for r in a7ab6f907f87688652931cf04a0e2d9cf79e8a4a 0a5602c d62d48b~1; do docker build -q --build-arg GCANNON_REF=$r -t g -f docker/gcannon.Dockerfile docker || continue
echo "PROBE gcannon $r"; docker run --rm --network host --security-opt seccomp=unconfined --ulimit memlock=-1:-1 g http://localhost:8099/ -c 8 -t 1 -d 1s 2>&1 | grep -i "ring\|requests"; done
exit 0
