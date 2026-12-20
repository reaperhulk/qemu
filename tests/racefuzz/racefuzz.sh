#!/bin/bash
# [FP=jobs] racefuzz.sh arch cand from to : run the racefuzz.py programs; each needs 4 threads at once. A failing one stays in $TMPDIR/race-*.
here=$(cd "$(dirname "$0")" && pwd); export here
export a=$1 C=$2; case $a in riscv64) g=riscv64-linux-gnu-gcc;; ppc64le) g=powerpc64le-linux-gnu-gcc;; arm) g="arm-linux-gnueabihf-gcc -marm";; thumb) g="arm-linux-gnueabihf-gcc -mthumb";; esac; export g X
d=$(mktemp -d ${TMPDIR:-/tmp}/race-$a.XXXX); export d
one(){ w=$d/$1; mkdir $w; python3 -I $here/racefuzz.py $1 $w; $g -O$((1+$1%2)) -w $X -static -pthread $w/r.c -o $w/t 2>$w/err || { echo "BUILD $1"; head -3 $w/err; return; }
 timeout 120 $C $w/t > $w/out 2>&1; rc=$?; if [ $rc = 0 ]; then echo ok; rm -r $w; else echo "DIFF $1 rc $rc $(head -1 $w/out)"; fi; }
export -f one; seq $3 $4 | xargs -P${FP:-7} -I@ bash -c 'one @' | awk '/^ok/{n++;next}{print}END{print n+0 " ok"}'; rmdir $d 2>/dev/null
