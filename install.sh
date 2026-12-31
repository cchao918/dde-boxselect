#!/bin/bash
# Build and install the desktop box-selection layer-shell shim.
set -euo pipefail

SRC_DIR="$(cd "$(dirname "$0")" && pwd)"
BUILD_DIR="$SRC_DIR/build"
LIB_DIR="/usr/local/lib/dde-boxselect"
DROP_IN="$HOME/.config/systemd/user/dde-shell-plugin@org.deepin.ds.desktop.service.d/boxselect.conf"
UNIT="dde-shell-plugin@org.deepin.ds.desktop.service"

mkdir -p "$BUILD_DIR"
gcc -O2 -Wall -Wextra -o "$BUILD_DIR/watcher-helper" "$SRC_DIR/src/watcher-helper.c"
g++ -shared -fPIC -O2 -Wall -Wextra -std=c++17 \
    -o "$BUILD_DIR/libdde-boxselect.so" \
    "$SRC_DIR/src/dde-boxselect.cpp" \
    -I"$SRC_DIR/src" \
    $(pkg-config --cflags --libs Qt6Core Qt6Gui Qt6Widgets wayland-client) -ldl

if [ "${1:-}" = "--no-install" ]; then
    echo "Built $BUILD_DIR/libdde-boxselect.so"
    exit 0
fi

sudo install -d -m 0755 "$LIB_DIR"
sudo install -m 0755 "$BUILD_DIR/libdde-boxselect.so" "$LIB_DIR/libdde-boxselect.so"
sudo install -m 0755 "$BUILD_DIR/watcher-helper" "$LIB_DIR/watcher-helper"

mkdir -p "$(dirname "$DROP_IN")"
cat > "$DROP_IN" <<EOF
[Service]
Environment=LD_PRELOAD=$LIB_DIR/libdde-boxselect.so
EOF

systemctl --user daemon-reload
systemctl --user restart "$UNIT"

echo "Installed. Desktop component restarted; box selection now keeps working across windows."
echo "Disable with: $SRC_DIR/uninstall.sh"
