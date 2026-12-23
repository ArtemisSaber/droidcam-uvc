#!/bin/bash
# Usage: sudo ./install.sh            install, start now and at every boot
#        sudo ./install.sh uninstall  remove everything again
set -euo pipefail
cd "$(dirname "$(readlink -f "$0")")"
[ "$(id -u)" = 0 ] || { echo "Run with sudo."; exit 1; }
units="droidcam-uvc.service droidcam-uvc-sleep.service"
if [ "${1:-}" = uninstall ]; then
    systemctl disable --now $units || true
    rm -f /usr/local/bin/droidcam-uvc /usr/local/bin/droidcam-uvc-gui /etc/droidcam-uvc.conf \
          /usr/local/share/applications/droidcam-uvc-gui.desktop /usr/local/lib/sysusers.d/droidcam-uvc.conf
    for u in droidcam-uvc droidcam-uvc-net; do userdel "$u" 2>/dev/null || true; done
    for u in $units; do rm -f "/etc/systemd/system/$u"; done
    systemctl daemon-reload
    echo "Removed."
    exit 0
fi
[ -x droidcam-uvc ] && [ -x droidcam-uvc-gui ] || { echo "Build it first: make"; exit 1; }
install -Dm644 -o root -g root droidcam-uvc.sysusers /usr/local/lib/sysusers.d/droidcam-uvc.conf
systemd-sysusers /usr/local/lib/sysusers.d/droidcam-uvc.conf
install -Dm755 -o root -g root droidcam-uvc /usr/local/bin/droidcam-uvc
install -Dm755 -o root -g root droidcam-uvc-gui /usr/local/bin/droidcam-uvc-gui
install -Dm644 -o root -g root droidcam-uvc-gui.desktop /usr/local/share/applications/droidcam-uvc-gui.desktop
for u in $units; do install -Dm644 -o root -g root "$u" "/etc/systemd/system/$u"; done
old_ip=$(sed -n 's/^PHONE_IP=//p' /etc/droidcam-uvc.conf 2>/dev/null | tail -1 || true)
if ! grep -q '^ROTATE=' /etc/droidcam-uvc.conf 2>/dev/null; then    # new or older config: keep the phone address
    sed "s|^PHONE_IP=.*|PHONE_IP=$old_ip|" droidcam-uvc.conf > /etc/droidcam-uvc.conf
    chmod 644 /etc/droidcam-uvc.conf
fi
# Settings that are new since the file was made, each with its explanation.
for key in PORT AUTO_ROTATE CENTER_STAGE STABILIZE RESOLUTION FPS; do
    grep -q "^$key=" /etc/droidcam-uvc.conf && continue
    { echo; awk -v RS= -v key="$key" '$0 ~ "\n" key "="' droidcam-uvc.conf; } >> /etc/droidcam-uvc.conf
done
# The person installing owns the settings, so the app can save them without a password.
owner=${SUDO_UID:-${PKEXEC_UID:-0}}
chown "$owner" /etc/droidcam-uvc.conf
systemctl daemon-reload
systemctl enable droidcam-uvc-sleep.service
systemctl enable droidcam-uvc.service
systemctl restart droidcam-uvc.service
sleep 2
systemctl --no-pager --lines=5 status droidcam-uvc.service
