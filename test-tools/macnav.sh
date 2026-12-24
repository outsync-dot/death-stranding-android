# macnav.sh X : start screen, tap frame-gen mode at X (307 off, 741 x2), Play, Continue, notices, measure
P=/data/local/tmp/pad.sh
am force-stop ch.plum.dsmachlator; sleep 1
monkey -p ch.plum.dsmachlator -c android.intent.category.LAUNCHER 1 >/dev/null 2>&1; sleep 5
input tap $1 636; sleep 1; screencap -p /data/local/tmp/mac_mode.png; input tap 960 330; sleep 48
screencap -p /data/local/tmp/mac_menu.png
sh $P a; sleep 40; sh $P a; sleep 13; sh $P a; sleep 13; sh $P a; sleep 10
logcat -c; g=0; i=0; while [ $i -lt 15 ]; do x=$(cat /sys/class/kgsl/kgsl-3d0/gpu_busy_percentage); g=$((g+${x%% *})); i=$((i+1)); sleep 2; done
{ echo "== mac mode $1 gpu $((g/15))%"; logcat -d | grep -E 'Present frame|pace gen|Display timing' | tail -6 | cut -c1-200; echo "END mac$1"; } >> /data/local/tmp/ab.log
screencap -p /data/local/tmp/mac_$1.png
