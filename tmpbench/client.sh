/hello; echo "hello: exit $?"
/least; echo "least: exit $?"
for how in tasks batch standing; do
  /echo fibers $how 7000 & p=$!
  for i in 1 2 3 4 5 6 7 8 9 10; do { exec 3<>/dev/tcp/127.0.0.1/7000; } 2>/dev/null && break; /usr/bin/sleep 0.1; done
  echo "ping $how" >&3; read -t 5 -u 3 x; echo "got: $x"; exec 3>&-; kill $p; wait $p 2>/dev/null
done
