#!/bin/sh
# Apply the side slide switch's position to the configured action.
#
#   side-switch apply [back|front]   position given (from /etc/rc.button)
#   side-switch apply                read the position from the GPIO
#   side-switch position             print back, front or unknown
#
# Config: /etc/config/side-switch (action, on_position).

. /lib/functions.sh

SWITCH_GPIO=35		# GPIO35, active high: back = high, front = low

position() {
	# pinctrl-msm's debugfs line: " gpio35  : in  high func0 2mA pull up"
	local line

	line=$(grep -m1 "gpio$SWITCH_GPIO " /sys/kernel/debug/gpio 2>/dev/null)
	case "$line" in
	*" high "*) echo back ;;
	*" low "*) echo front ;;
	*) echo unknown ;;
	esac
}

apply_tailscale() {
	local on="$1"

	[ -x /etc/init.d/tailscale ] || return 0
	if [ "$on" = 1 ]; then
		/etc/init.d/tailscale enable
		/etc/init.d/tailscale running || /etc/init.d/tailscale start
		logger -t side-switch "switch $pos: Tailscale on"
	else
		/etc/init.d/tailscale stop
		/etc/init.d/tailscale disable
		logger -t side-switch "switch $pos: Tailscale off"
	fi
}

case "$1" in
position)
	position
	;;
apply)
	pos="$2"
	[ -n "$pos" ] || pos=$(position)
	case "$pos" in
	back|front) ;;
	*) logger -t side-switch "switch position unknown, nothing done"; exit 0 ;;
	esac

	config_load side-switch
	config_get action main action none
	config_get on_position main on_position back
	on=0
	[ "$pos" = "$on_position" ] && on=1

	case "$action" in
	tailscale) apply_tailscale "$on" ;;
	esac
	;;
*)
	echo "usage: $0 apply [back|front] | position" >&2
	exit 2
	;;
esac
