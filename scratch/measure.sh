#!/bin/bash
# measure.sh <label> <runs> <at once>: growth as a multiple of the Document, and how many runs failed.
export LD_LIBRARY_PATH=/opt/opencv/lib
label=$1 runs=$2 jobs=$3 out=$(mktemp -d)
seq "$runs" | xargs -P "$jobs" -I{} sh -c "timeout 900 /build/streaming-service-test > $out/{}.log 2>&1; echo \$? > $out/{}.exit"
for i in $(seq "$runs"); do
  r=$(sed -n 's/^collector-document emission: peak RSS growth \([0-9]*\) bytes, Document serialized \([0-9]*\) bytes$/\1 \2/p' "$out/$i.log" | awk '{printf "%.3f", $1/$2}')
  echo "RUN $label $i ratio=${r:-none} exit=$(cat "$out/$i.exit") $(grep '^PROBE' "$out/$i.log")"
  if [ -z "$r" ]; then tail -5 "$out/$i.log"; fi
done | tee "$out/all"
grep '^RUN' "$out/all" | awk -v l="$label" '{split($4,a,"=");split($5,e,"="); if(a[2]!="none"){v=a[2]+0; if(!n||v<min)min=v; if(v>max)max=v; n++} if(e[2]!=0)f++} END{printf "SUMMARY %s runs=%d measured=%d min=%.3f max=%.3f failed=%d\n",l,NR,n,min,max,f}'
