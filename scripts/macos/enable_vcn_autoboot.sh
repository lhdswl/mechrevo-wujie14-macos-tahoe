#!/usr/bin/env bash
set -euo pipefail

# Enable (or --disable) automatic boot-time VCN 4.0.2 bring-up (local.vcnboot)
# alongside /Library/GPUBundles/PhxVADriver.bundle native VideoToolbox HW decode.
#
# Safety kill-switches (instant, zero reboot needed):
#   Disable VCN boot:   touch /Users/Shared/gpu/vcnup/off
#   Disable PhxVADriver: sudo touch /Library/GPUBundles/phxva-off && killall VTDecoderXPCService VTEncoderXPCService

PLIST_SRC="/Users/Shared/gpu/vcnup/local.vcnboot.plist"
PLIST_DST="/Library/LaunchDaemons/local.vcnboot.plist"
VCNBOOT="/Users/Shared/gpu/vcnup/vcnboot.sh"

if [ "${1:-}" = "--disable" ]; then
  echo "[vcn-autoboot] Disabling local.vcnboot LaunchDaemon ..."
  sudo launchctl bootout system/local.vcnboot 2>/dev/null || true
  sudo rm -f "$PLIST_DST"
  sudo touch /Users/Shared/gpu/vcnup/off
  echo "[vcn-autoboot] Disabled. (To also disable PhxVADriver immediately: sudo touch /Library/GPUBundles/phxva-off && killall VTDecoderXPCService VTEncoderXPCService)"
  exit 0
fi

if [ ! -f "$PLIST_SRC" ] || [ ! -f "$VCNBOOT" ]; then
  echo "ERROR: Missing $PLIST_SRC or $VCNBOOT" >&2
  exit 1
fi

if [ ! -d "/Library/GPUBundles/PhxVADriver.bundle" ]; then
  echo "WARNING: /Library/GPUBundles/PhxVADriver.bundle is not installed yet."
fi

# Ensure vcnboot.sh refreshes VT XPC services after adopting VCN so early apps see HW decode immediately
if ! grep -q 'killall VTDecoderXPCService' "$VCNBOOT"; then
  sudo perl -0777 -i -pe 's/(sysctl -n debug\.phxvcn_stat \| cut -c1-60)/$1\n  killall VTDecoderXPCService VTEncoderXPCService 2>\/dev\/null || true/' "$VCNBOOT"
fi

sudo rm -f /Users/Shared/gpu/vcnup/off /var/db/vcnboot.pending /Library/GPUBundles/phxva-off
sudo cp "$PLIST_SRC" "$PLIST_DST"
sudo chown root:wheel "$PLIST_DST"
sudo chmod 644 "$PLIST_DST"
sudo launchctl bootout system/local.vcnboot 2>/dev/null || true
sudo launchctl bootstrap system "$PLIST_DST"

echo "[vcn-autoboot] Installed $PLIST_DST"
echo "  - Auto-boot safety net: /var/db/vcnboot.pending (auto-creates /Users/Shared/gpu/vcnup/off on boot failure)"
echo "  - VCN kill-switch:      touch /Users/Shared/gpu/vcnup/off"
echo "  - PhxVA kill-switch:    sudo touch /Library/GPUBundles/phxva-off && killall VTDecoderXPCService VTEncoderXPCService"
echo "  - Log file:             /var/log/vcnboot.log"
