#!/bin/bash
# Remove the desktop box-selection shim.
set -euo pipefail

LIB_DIR="/usr/local/lib/dde-boxselect"
DROP_IN="$HOME/.config/systemd/user/dde-shell-plugin@org.deepin.ds.desktop.service.d/boxselect.conf"
UNIT="dde-shell-plugin@org.deepin.ds.desktop.service"

rm -f "$DROP_IN"
systemctl --user daemon-reload
systemctl --user restart "$UNIT" || true
sudo rm -rf "$LIB_DIR"
rm -f /tmp/dde-boxselect.log

echo "Uninstalled. Desktop component restarted without the shim."
