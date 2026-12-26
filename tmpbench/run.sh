# In Docker with the rules it comes with: the programs of e2e/fibers and the README's examples, in an empty image.
set -u
uname -r; docker version --format 'docker {{.Server.Version}}'; docker info --format '{{.SecurityOptions}}'
tar c -T /dev/null | docker import - pion-empty
D="-v /usr:/usr:ro -v /lib:/lib:ro -v /lib64:/lib64:ro"; bad=0
(docker run --rm --network none -e PION_AIO_REQUIRE_EPOLL=1 -v "$PWD/e2e-fibers:/fibers:ro" $D pion-empty /fibers >f.log 2>&1; echo "exit $?" >>f.log) &
(PION_AIO_REQUIRE_URING=1 ./e2e-fibers >u.log 2>&1; echo "exit $?" >>u.log) &
(docker run --rm --network none -v "$PWD/examples-hello:/hello:ro" -v "$PWD/e2e-least:/least:ro" -v "$PWD/examples-echo:/echo:ro" -v "$PWD/client.sh:/client.sh:ro" $D pion-empty /usr/bin/bash /client.sh >e.log 2>&1) &
wait
for f in f u e; do echo "== $f"; cat $f.log; done
grep -q '^exit 0$' f.log || bad=1; grep -q '^exit 0$' u.log || bad=1
[ "$(grep -c '^got: ping ' e.log)" = 3 ] && grep -q '^hello: exit 0$' e.log && grep -q '^least: exit 0$' e.log || bad=1
echo "bad $bad"; exit $bad
