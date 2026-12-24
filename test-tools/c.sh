# c.sh NAME ENV : menu -> Continue -> settle -> 30 s measurement
T=/data/local/tmp; U=/storage/emulated/0/Android/data/ch.plum.dsrecomp/files/user; L=$U/runtime.log; O=$T/ab.log; N=$1
sh $T/tomenu.sh "$2" | grep -q MENU || { echo "== $N no menu" >> $O; exit; }
sh $T/pad.sh a; sleep 26
i=0; while [ $i -lt 6 ]; do input swipe 960 749 960 749 250; sleep 10; i=$((i+1)); done; input swipe 960 737 960 737 250; sleep 14
n=$(wc -l < $L); g=0; i=0; while [ $i -lt 15 ]; do x=$(cat /sys/class/kgsl/kgsl-3d0/gpu_busy_percentage); g=$((g+${x%% *})); i=$((i+1)); sleep 2; done
{ echo "== $N [$2] gpu $((g/15))% pid $(pidof ch.plum.dsrecomp:game) $(grep MemAvail /proc/meminfo)"; tail -n +$n $L | grep -aE 'dxgi. [0-9.]+ fps'; grep -aE 'rejected|override' $L; } >> $O
screencap -p $T/c_$N.png
