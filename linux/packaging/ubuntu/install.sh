#!/usr/bin/env bash
# TailRemote installer for Ubuntu / Kubuntu 24.04 and 26.04 (amd64, arm64).
#
#   curl -fsSL https://github.com/vitkin/tailremote/releases/latest/download/install-ubuntu.sh | bash
#
# Downloads the .deb for this architecture from the GitHub release (built on
# Ubuntu 24.04, so one package serves 24.04 and 26.04), verifies it against
# SHA256SUMS.txt, installs it with apt (dependencies resolved by apt; sudo is
# used for that step only), lets this user run `tailscale serve` when
# Tailscale is installed, and starts the per-user systemd service. Run it as
# your normal user, not as root.
#
# Options:  --version X.Y.Z[+kdeN]  install that release instead of the latest
#           --no-start              install only; do not enable/start the service
#           --no-tailscale          do not change Tailscale's operator setting
# Env:      TAILREMOTE_REPO         owner/repo to download from (default: vitkin/tailremote)
#           TAILREMOTE_BASE_URL     download directory override (testing)
set -euo pipefail

REPO="${TAILREMOTE_REPO:-vitkin/tailremote}"
WANT_VERSION=""
START=1
TAILSCALE=1
while [ $# -gt 0 ]; do
  case "$1" in
    --version) WANT_VERSION="${2:?--version needs a value}"; shift 2 ;;
    --no-start) START=0; shift ;;
    --no-tailscale) TAILSCALE=0; shift ;;
    -h|--help) sed -n '2,19p' "$0" 2>/dev/null || true; exit 0 ;;
    *) echo "Unknown option: $1" >&2; exit 2 ;;
  esac
done

say()  { printf '\033[1m==>\033[0m %s\n' "$*"; }
warn() { printf '\033[33mwarning:\033[0m %s\n' "$*" >&2; }
die()  { printf '\033[31merror:\033[0m %s\n' "$*" >&2; exit 1; }

[ "$(id -u)" -ne 0 ] || die "run this as your normal user (it uses sudo only for apt); the host runs per user."
[ -r /etc/os-release ] || die "cannot read /etc/os-release"
# Read in a subshell: os-release defines VERSION, NAME, ... which must not leak.
CODENAME="$(. /etc/os-release && echo "${UBUNTU_CODENAME:-${VERSION_CODENAME:-}}")"
PRETTY="$(. /etc/os-release && echo "${PRETTY_NAME:-unknown}")"
case "$CODENAME" in
  noble)    REL=24.04 ;;
  resolute) REL=26.04 ;;
  *) die "unsupported system '$PRETTY': TailRemote packages exist for Ubuntu 24.04 and 26.04 (and derivatives based on them)." ;;
esac
ARCH="$(dpkg --print-architecture)"
case "$ARCH" in amd64|arm64) ;; *) die "unsupported architecture $ARCH (amd64 and arm64 only)" ;; esac
for c in curl sha256sum sudo apt-get; do command -v "$c" >/dev/null || die "missing '$c'"; done

WANT_VERSION="${WANT_VERSION#v}"
if [ -n "${TAILREMOTE_BASE_URL:-}" ]; then
  BASE="${TAILREMOTE_BASE_URL%/}"
elif [ -n "$WANT_VERSION" ]; then
  BASE="https://github.com/$REPO/releases/download/v${WANT_VERSION}"
else
  BASE="https://github.com/$REPO/releases/latest/download"
fi
if [ -n "$WANT_VERSION" ]; then
  DEB="tailremote-${WANT_VERSION}-${ARCH}.deb"
else
  DEB="tailremote-${ARCH}.deb"
fi

TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT
say "Downloading $DEB (Ubuntu $REL, $ARCH) from $BASE"
proto=(--proto '=https')
[ -n "${TAILREMOTE_BASE_URL:-}" ] && proto=()
curl -fsSL "${proto[@]}" -o "$TMP/$DEB" "$BASE/$DEB" </dev/null || die "download failed: $BASE/$DEB"
curl -fsSL "${proto[@]}" -o "$TMP/SHA256SUMS.txt" "$BASE/SHA256SUMS.txt" </dev/null || die "download failed: $BASE/SHA256SUMS.txt"
want="$(awk -v f="$DEB" '$2 == f || $2 == "*"f {print $1}' "$TMP/SHA256SUMS.txt" | head -1)"
[ -n "$want" ] || die "$DEB is not listed in SHA256SUMS.txt"
got="$(sha256sum "$TMP/$DEB" | awk '{print $1}')"
[ "$want" = "$got" ] || die "checksum mismatch for $DEB (expected $want, got $got)"
say "Checksum OK ($got)"

# apt's sandbox user must be able to read the file.
chmod 755 "$TMP"; chmod 644 "$TMP/$DEB"
say "Installing with apt (sudo may ask for your password)"
# stdin from /dev/null: apt never stops for terminal input, even under curl | bash or | tee.
sudo env DEBIAN_FRONTEND=noninteractive NEEDRESTART_SUSPEND=1 \
  apt-get install -y -qq -o Dpkg::Use-Pty=0 "$TMP/$DEB" </dev/null \
  || die "apt-get install failed"
say "Installed $(dpkg-query -W -f='tailremote ${Version}' tailremote)"

if [ "$TAILSCALE" = 1 ] && command -v tailscale >/dev/null; then
  if tailscale debug prefs </dev/null 2>/dev/null | grep -q "\"OperatorUser\": *\"$USER\""; then
    say "Tailscale: this user can already run 'tailscale serve'"
  else
    say "Tailscale: allowing $USER to run 'tailscale serve' (sudo tailscale set --operator=$USER)"
    sudo tailscale set --operator="$USER" </dev/null || warn "could not set the Tailscale operator; Tailscale mode needs it (or run the host with --no-serve)"
  fi
elif [ "$TAILSCALE" = 1 ]; then
  warn "Tailscale is not installed: use Direct Network mode, or install Tailscale (https://tailscale.com/download/linux) for HTTPS access from your tailnet."
fi

if [ "$START" = 1 ]; then
  systemctl --user daemon-reload </dev/null 2>/dev/null || true
  if systemctl --user is-active --quiet graphical-session.target 2>/dev/null; then
    systemctl --user enable tailremote-host.service </dev/null
    # restart: picks up the new binary on upgrades, starts it on fresh installs
    systemctl --user restart tailremote-host.service </dev/null
    say "Host started (systemctl --user status tailremote-host.service)"
    sleep 3
    tailremote status </dev/null 2>/dev/null | grep -E '^(Status|URL|Direct|Displays|Subsystems|GPU/Enc):' || true
  elif systemctl --user enable tailremote-host.service </dev/null 2>/dev/null; then
    say "Service enabled; it starts with your next graphical login (no desktop session found right now)."
  else
    warn "could not reach your systemd user manager; enable later with: systemctl --user enable --now tailremote-host.service"
  fi
fi

say "Done. On first viewer connection, pick the screen in the KDE Plasma dialog."
say "Then run 'tailremote status' for your viewer URL. Guide: https://github.com/$REPO/blob/main/docs/kde-portal-capture-plan.md"
