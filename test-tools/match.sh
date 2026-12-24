# match.sh NAME ENV : menu, Mac-matched graphics, verify the saved file, Continue, measure 40 s
P=/data/local/tmp/pad.sh; E=/dev/input/event7; U=/storage/emulated/0/Android/data/ch.plum.dsrecomp/files/user; L=$U/runtime.log; O=/data/local/tmp/ab.log
out(){ echo "$1" >> $O; echo "END $N" >> $O; exit 1; }
N=$1
sh /data/local/tmp/tomenu.sh "$2" | grep -q MENU || out "== $N failed to reach the menu"
sh $P down down down down a; sleep 2; sh $P down down down down down down a; sleep 2
sh $P down down down down left left down down down down left left down down down down down down down right right right down down down left left down left left; sleep 1
sendevent $E 1 304 1; sendevent $E 0 0 0; sleep 2.5; sendevent $E 1 304 0; sendevent $E 0 0 0; sleep 4
C=$(tr -d '\r"' < $U/ds_settings.cfg)
for k in "wait_vsync 0" "postprocess_dof 0" "postprocess_motionblur 0" "postprocess_ssr 1" "postprocess_ao 1" "lod_scale 2" "max_shadowmap_size 2" "amd_fsr2 1" "amd_fsr2_mode 1"; do echo "$C" | grep -qx "$k" || out "== $N mismatch: wanted $k, got $(echo "$C" | grep "^${k% *} ")"; done
sh $P b; sleep 2; sh $P up up up up; sleep 1; screencap -p /data/local/tmp/m_menu.png; sh $P a; sleep 26
i=0; while [ $i -lt 6 ]; do input swipe 960 749 960 749 250; sleep 12; i=$((i+1)); done; input swipe 960 737 960 737 250; sleep 8
[ -z "$(pidof ch.plum.dsrecomp:game)" ] && out "== $N game died: $(logcat -d -v time | grep 'lowmemorykiller.*Kill .ch' | tail -1 | cut -c1-160)"
n=$(wc -l < $L); g=0; i=0; while [ $i -lt 20 ]; do x=$(cat /sys/class/kgsl/kgsl-3d0/gpu_busy_percentage); g=$((g+${x%% *})); i=$((i+1)); sleep 2; done
{ echo "== $N [$2] matched, gpu $((g/20))% pid $(pidof ch.plum.dsrecomp:game) $(grep MemAvail /proc/meminfo)"; tail -n +$n $L | grep -aE '^\[fg\] [0-9]|dxgi. [0-9.]+ fps' | tail -5; echo "END $N"; } >> $O
screencap -p /data/local/tmp/m_$N.png
