#!/bin/bash
# Run only in disposable clean distro qualification containers.
set -euo pipefail
export DEBIAN_FRONTEND=noninteractive
test "$(id -u)" = 0
test -c /dev/fuse
test -r /dev/fuse && test -w /dev/fuse
cat /etc/os-release
uname -m
dpkg --print-architecture
test "$(dpkg-query -W -f='${db:Status-Status}' fusepfs3 2>/dev/null || true)" != installed
cd /artifact
sha256sum -c SHA256SUMS
set -- ./*.deb
test "$#" = 1
pkg="$1"
test "$(dpkg-deb -f "$pkg" Architecture)" = "$(dpkg --print-architecture)"
dpkg-deb -f "$pkg" Package Version Architecture Depends
apt-get update
# Install with no optional recommendations and without any build prerequisites.
apt-get install -y --no-install-recommends "$pkg"
dpkg-query -W -f='${Package} ${Version} ${Architecture} ${db:Status-Status}\n' fusepfs3
apt-get check
test -z "$(dpkg --audit)"
fusepfs3 --version | grep -F '0.20.0-dev1'
for elf in /usr/bin/fusepfs3 /usr/bin/pfs3tool /usr/bin/pfs3rw /usr/lib/amidisk/pfs3check; do
  test -x "$elf"
  deps=$(ldd "$elf")
  printf '%s\n' "$deps"
  if grep -F 'not found' <<<"$deps"; then exit 1; fi
done
(cd /usr/lib/amidisk/handlers && sha256sum -c SHA256SUMS)
/usr/bin/python3 -c "import gi, cairo; gi.require_version('Gtk','4.0'); from gi.repository import Gtk; print('GTK',Gtk.get_major_version(),Gtk.get_minor_version(),Gtk.get_micro_version())"
# These are test/display-server utilities, not build or application dependencies.
apt-get install -y --no-install-recommends xvfb xauth fonts-dejavu-core dbus-x11
useradd -m -s /bin/bash lp3qa
runuser -u lp3qa -- env GSK_RENDERER=cairo xvfb-run -a dbus-run-session -- timeout 120 amidisk-toolbox --self-test
runuser -u lp3qa -- /usr/bin/python3 /qa/test_installed_profiles.py
# Same-version reinstall and second GUI start, then verify clean removal.
dpkg -i "$pkg"
apt-get check
runuser -u lp3qa -- env GSK_RENDERER=cairo xvfb-run -a dbus-run-session -- timeout 120 amidisk-toolbox --self-test
dpkg -r fusepfs3
test ! -e /usr/bin/fusepfs3
test ! -e /usr/bin/amidisk-toolbox
test -z "$(dpkg --audit)"
echo 'PASS fresh install, dependency resolution, all four installed FUSE profiles, GTK self-test, reinstall and removal'
