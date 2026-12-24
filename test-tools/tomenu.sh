# tomenu.sh ENV : launcher -> Play -> notice -> main menu; exits 1 if the game is not running
U=/storage/emulated/0/Android/data/ch.plum.dsrecomp/files/user; L=$U/runtime.log
setprop debug.wdrecomp.env "$1"
am force-stop ch.plum.dsrecomp; sleep 2
monkey -p ch.plum.dsrecomp -c android.intent.category.LAUNCHER 1 >/dev/null 2>&1; sleep 5
screencap -p /data/local/tmp/launcher.png
i=0; while [ -z "$(pidof ch.plum.dsrecomp:game)" ] && [ $i -lt 3 ]; do input tap 302 416; sleep 5; i=$((i+1)); done
[ -z "$(pidof ch.plum.dsrecomp:game)" ] && { setprop debug.wdrecomp.env ""; echo NOTSTARTED; exit 1; }
i=0; while [ $i -lt 40 ]; do sleep 2; grep -q 'SteamInput006#37 called 3000 ' $L && break; i=$((i+1)); done; sleep 8
input swipe 960 709 960 709 250; sleep 26
setprop debug.wdrecomp.env ""
[ -z "$(pidof ch.plum.dsrecomp:game)" ] && { echo DIED; exit 1; }
echo MENU
