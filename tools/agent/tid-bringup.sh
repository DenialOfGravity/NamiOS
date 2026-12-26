#!/bin/bash
pa() { "$(dirname "$(readlink -f "${BASH_SOURCE[0]}")")/pa" "$@"; }	# pa27 of this checkout, never ~/bin/pa (iOS 16)
# Touch ID bring-up for ws-tid-g/h kernels. sweetfpcd is started BEFORE biometrickitd's first catacomb load
# (biometrickitd loads at first unlock; if sweetfpcd is offline the load fails and is not retried).
# Usage: tid-bringup5.sh LOGTAG [WAKE]
tag=${1:-tid25}; wake=${2:-0}
for i in $(seq 1 20); do pa sh 'true' >/dev/null 2>&1 && break; sleep 3; done
set -x
pa state set nami.input.fpc 3 --temp
pa state set nami.sec.passcode 1 --temp
pa state set nami.display.fb_sleep_blank 1 --temp
pa state set nami.ufs.rpmb 1 --temp
pa state set nami.input.mesa_match 2 --temp
pa state set nami.input.mesa_catacomb 7 --temp
pa state set nami.input.mesa_offline 1 --temp
pa state set nami.sec.passcode_biostate 1 --temp
pa state set nami.input.mesa_fix 0x17 --temp
pa state set nami.input.mesa_lockout 0xf --temp
pa state set nami.sec.passcode_bio_buzz 0x7f000c --temp
[ "$wake" != 0 ] && pa state set nami.input.mesa_wake $wake --temp
pa state set nami.input.mesa 0 --temp
pa sh '/var/local/bin/namictl kill biometrickitd'
pa state set nami.input.mesa 3 --temp
pa sh '/var/local/bin/namictl kill biometrickitd'
sleep 2
pa sh '/var/local/bin/namictl respring'
sleep 8
pa sh "/var/local/bin/psx | grep -E 'biometrickitd|sweetfpcd|SpringBoard'; for k in input.mesa input.mesa_catacomb input.mesa_lockout input.mesa_wake sec.passcode_biostate; do /var/local/bin/sctl nami.\$k; done; grep -E 'start|bridge' /var/local/tmp/sweetfpcd.log | head -3"
