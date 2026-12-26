uname -r; nproc; free -m | sed -n 2p
gcc -std=gnu11 -O2 -Wall rings.c -lpthread -o rings || exit 1
for n in 1 4; do for h in none left undone poked none:c left:c undone:c left:t undone:t; do timeout 60 ./rings $h 256 8192 $n 1; done; done
for h in none left undone; do timeout 60 ./rings $h 10 24 4 1; timeout 60 ./rings $h 4096 8200 4 1; done
