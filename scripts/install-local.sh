#!/usr/bin/env bash
# Local install for the cmake-build-debug iteration loop (NOT the package path).
#
# Exists because the hand-run two-command form
#     sudo install -Dm755 cmake-build-debug/sunshine /usr/bin/apollo && sudo setcap cap_sys_admin+p /usr/bin/apollo
# can half-apply silently. If the setcap half never runs, the binary still
# installs and still starts; the only symptom is a non-fatal startup log line
# and the loss of the KMS capture backend. That is exactly what happened
# between 2026-06-22 and 2026-08-09 and went unnoticed for seven weeks.
# Confirmed after the fact from the inode's ctime (equal to mtime, so no xattr
# was ever written) across every snapper snapshot of /usr/bin/apollo.
#
# The packaged path already handles this: PKGBUILD + apollo.install run
# do_setcap from post_install and post_upgrade. This script is the equivalent
# for the local cmake path, and it verifies the result instead of trusting an
# exit code.

set -euo pipefail

REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
BUILD_DIR="${BUILD_DIR:-$REPO_ROOT/cmake-build-debug}"
TARGET="${TARGET:-/usr/bin/apollo}"
SERVICE="apollo.service"

do_build=0
no_restart=0
for arg in "$@"; do
  case "$arg" in
    --build)      do_build=1 ;;
    --no-restart) no_restart=1 ;;
    -h|--help)
      echo "usage: $(basename "$0") [--build] [--no-restart]"
      exit 0
      ;;
    *) echo "unknown argument: $arg" >&2; exit 2 ;;
  esac
done

if (( do_build )); then
  echo "==> Building sunshine"
  cmake --build "$BUILD_DIR" --target sunshine
fi

BINARY="$BUILD_DIR/sunshine"
if [[ ! -e "$BINARY" ]]; then
  echo "!! no binary at $BINARY (pass --build, or set BUILD_DIR)" >&2
  exit 1
fi

echo "==> Stopping $SERVICE"
systemctl --user stop "$SERVICE" 2>/dev/null || true

echo "==> Installing $BINARY -> $TARGET"
sudo install -Dm755 "$BINARY" "$TARGET"

echo "==> Applying capabilities"
sudo setcap cap_sys_admin+p "$TARGET"

# Verify rather than trust the exit status. This is the step that went missing
# before, and a half-installed binary that merely logs a warning at startup is
# precisely the failure mode this script exists to make impossible.
got="$(getcap "$TARGET" 2>/dev/null || true)"
if [[ "$got" != *cap_sys_admin* ]]; then
  echo "!! setcap did not stick on $TARGET (got: '${got:-none}')" >&2
  echo "!! not leaving a half-installed binary behind; fix and re-run" >&2
  exit 1
fi
echo "   verified: $got"

# The packaged install ships these rules; the local path has to do it itself.
# Without them /dev/uhid stays root-only and the virtual DualSense pad is
# disabled ("Gamepad ds5 is disabled due to Permission denied").
RULES_SRC="$REPO_ROOT/src_assets/linux/misc/60-sunshine.rules"
RULES_DST="/etc/udev/rules.d/60-apollo.rules"
if [[ -f "$RULES_SRC" ]] && ! cmp -s "$RULES_SRC" "$RULES_DST"; then
  echo "==> Installing udev rules -> $RULES_DST"
  sudo install -Dm644 "$RULES_SRC" "$RULES_DST"
  sudo udevadm control --reload-rules
  sudo udevadm trigger --name-match=uhid --name-match=uinput
fi

if (( no_restart )); then
  echo "==> Skipping restart (--no-restart); start it with:"
  echo "    systemctl --user start $SERVICE"
else
  echo "==> Restarting $SERVICE"
  systemctl --user reset-failed "$SERVICE" 2>/dev/null || true
  systemctl --user restart "$SERVICE"
fi

echo "==> Done"
