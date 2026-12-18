# Ubuntu / Kubuntu packaging

Builds a native `.deb` for Ubuntu / Kubuntu 24.04 and 26.04 (amd64/arm64).

## Build locally

```sh
linux/packaging/ubuntu/build-deb.sh --version 2.2.0+kde2
```

The package is written to `dist/` as
`tailremote_<version>+ubuntu<release>_<arch>.deb`. The script copies tracked
and non-ignored working-tree files to a scratch directory, stamps the
version into `debian/changelog`, and builds with `dpkg-buildpackage`.

Build dependencies (on Ubuntu 26.04):

```sh
sudo apt install debhelper cmake ninja-build pkgconf libwayland-dev \
  wayland-protocols libpipewire-0.3-dev libssl-dev libsystemd-dev \
  libei-dev libxkbcommon-dev python3
```

Install the result with:

```sh
sudo apt install ./dist/tailremote_*.deb
systemctl --user enable --now tailremote-host.service
```

## Release workflow

`.github/workflows/release-ubuntu.yml` is triggered by tags matching
`v*+kde*` (for example `v2.2.0+kde2`) or by manual dispatch. It builds one
package per Ubuntu release and architecture through
`.github/workflows/ubuntu-packages.yml`, runs lintian and uploads:

- `tailremote-<version>-ubuntu<release>-<arch>.deb`
- `tailremote-ubuntu<release>-<arch>.deb` (latest aliases)
- `install-ubuntu.sh`
- `SHA256SUMS.txt`

`install.sh` downloads the package for the running Ubuntu release and
architecture, verifies its SHA-256 checksum, installs it with `apt`, and
starts the user service. Run it as the normal desktop user, not as root.
