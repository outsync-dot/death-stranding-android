P=/data/local/tmp/pad.sh; E=/dev/input/event7; T=/data/local/tmp; L=/storage/emulated/0/Android/data/ch.plum.dsrecomp/files/user/runtime.log
sh $P b; sleep 2; sh $P up up up up; sleep 1; screencap -p $T/p_menu.png; sh $P a; sleep 26
i=0; while [ $i -lt 6 ]; do input swipe 960 749 960 749 250; sleep 9; i=$((i+1)); done; input swipe 960 737 960 737 250; sleep 6
[ -z "$(pidof ch.plum.dsrecomp:game)" ] && { echo DIED; logcat -d -v time | grep 'lowmemorykiller.*Kill .ch' | tail -1 | cut -c1-160; exit; }
n=$(wc -l < $L); g=0; i=0; while [ $i -lt 12 ]; do x=$(cat /sys/class/kgsl/kgsl-3d0/gpu_busy_percentage); g=$((g+${x%% *})); i=$((i+1)); sleep 2; done
echo "gpu $((g/12))% $(grep MemAvail /proc/meminfo)"; tail -n +$n $L | grep -aE '^\[fg\] [0-9]|dxgi. [0-9.]+ fps' | tail -6
screencap -p $T/p_still.png
