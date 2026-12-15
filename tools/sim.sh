#!/bin/sh
# Opens the simulated device and phone side by side in tmux, or explains how to start them by hand.
cd "$(dirname "$0")/.." || exit 1
image="${1:-library.lfs}"
if ! command -v tmux >/dev/null || [ ! -t 1 ]; then
    echo "Open two terminals in this folder:"
    echo "  1) tools/phone.py"
    echo "  2) ./gsm_device --fs $image"
    echo "With tmux installed (sudo apt install tmux), 'make sim' opens both at once."
    exit 0
fi
# The window closes when the device exits; the phone is stopped with it.
session="gsm-sim-$$"
tmux new-session -d -s "$session" -n sim "./gsm_device --fs '$image'; tmux kill-session -t '$session'" \; \
    set-option -t "$session" mouse on \; \
    set-option -t "$session" status-right " click a pane to type in it " \; \
    split-window -h -t "$session" "tools/phone.py; tmux kill-session -t '$session'" \; \
    select-pane -t "$session".0
[ -n "$TMUX" ] && exec tmux switch-client -t "$session"
exec tmux attach-session -t "$session"
