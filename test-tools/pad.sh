# pad.sh down|up|left|right|a|b|start|hold_up ... : presses on the built-in controller
E=/dev/input/event7
ax(){ sendevent $E 3 $1 $2; sendevent $E 0 0 0; sleep 0.05; sendevent $E 3 $1 0; sendevent $E 0 0 0; }
bt(){ sendevent $E 1 $1 1; sendevent $E 0 0 0; sleep 0.05; sendevent $E 1 $1 0; sendevent $E 0 0 0; }
for k in "$@"; do case $k in down) ax 17 1;; up) ax 17 -1;; left) ax 16 -1;; right) ax 16 1;; a) bt 304;; b) bt 305;; start) bt 315;; rb) bt 311;; lb) bt 310;; esac; sleep 0.6; done
