#!/bin/bash
# Build dist/ampdac-<version>-1.<arch>.rpm from the desktop Makefile artifacts.
# The binaries keep glibc symbol versions at 2.34, so the package installs on
# Fedora, RHEL 9 and current openSUSE. Needs rpmbuild (Debian package: rpm).
set -euo pipefail
root=$(CDPATH= cd -- "$(dirname "$0")/.." && pwd)
version=0.3.25
release=1
header="$root/packaging/rpm/glibc-floor.h"
arch=$(uname -m)
case "$arch" in
    x86_64|aarch64) ;;
    *)
        echo "build-rpm.sh: unsupported architecture $arch" >&2
        exit 1
        ;;
esac
if ! command -v rpmbuild >/dev/null 2>&1; then
    echo "build-rpm.sh: rpmbuild is not installed (Debian: the rpm package)" >&2
    exit 1
fi
libdir=$(rpm --eval '%_libdir')
libname=$(basename "$libdir")

cxxflags="-std=c++17 -fPIC -O2 -Wall -Wextra -Werror=return-type -Wno-unused-parameter -D_GNU_SOURCE -include $header"
make -C "$root" BUILD=build-rpm -j"$(nproc)" \
    CXXFLAGS="$cxxflags" \
    CC="gcc -include $header" \
    build-rpm/libampdac.so \
    build-rpm/ampdacd \
    build-rpm/ampdac-cli \
    build-rpm/libasound_module_pcm_ampdac.so

# ampdacd and ampdac-cli look up libampdac.so through RPATH. On Fedora that
# library lives in /usr/lib64, not the Debian /usr/lib the Makefile uses.
g++ -include "$header" $cxxflags -I"$root/include" -I"$root/compat" -o "$root/build-rpm/ampdacd" \
    "$root/src/ampdacd.cpp" -L"$root/build-rpm" -lampdac \
    -Wl,-rpath,'$ORIGIN/../'"$libname" -pthread
g++ -include "$header" $cxxflags -I"$root/include" -I"$root/compat" -o "$root/build-rpm/ampdac-cli" \
    "$root/examples/ampdac_cli.cpp" -L"$root/build-rpm" -lampdac \
    -Wl,-rpath,'$ORIGIN/../'"$libname"
strip --strip-unneeded \
    "$root/build-rpm/ampdacd" \
    "$root/build-rpm/ampdac-cli" \
    "$root/build-rpm/libampdac.so" \
    "$root/build-rpm/libasound_module_pcm_ampdac.so"

too_new=$(objdump -T \
    "$root/build-rpm/ampdacd" \
    "$root/build-rpm/ampdac-cli" \
    "$root/build-rpm/libampdac.so" \
    "$root/build-rpm/libasound_module_pcm_ampdac.so" \
    | grep -o 'GLIBC_[0-9.]*' | sort -u | awk -F'[_.]' '
        $2 + 0 > 2 { print; next }
        $2 + 0 == 2 && $3 + 0 > 34 { print }
    ')
if [ -n "$too_new" ]; then
    echo "build-rpm.sh: glibc symbols newer than 2.34:" >&2
    echo "$too_new" >&2
    exit 1
fi
if objdump -T "$root/build-rpm/libasound_module_pcm_ampdac.so" | grep -q 'ALSA_1'; then
    echo "build-rpm.sh: the ALSA plugin needs a symbol newer than ALSA_0.9" >&2
    exit 1
fi
export LC_ALL=C

stage=$(mktemp -d)
top=$(mktemp -d)
trap 'rm -rf "$stage" "$top"' EXIT
mkdir -p \
    "$stage/usr/bin" \
    "$stage$libdir/alsa-lib" \
    "$stage/usr/share/alsa/alsa.conf.d" \
    "$stage/etc/alsa/conf.d" \
    "$stage/usr/lib/systemd/system" \
    "$stage/usr/lib/udev/rules.d" \
    "$stage/usr/share/wireplumber/wireplumber.conf.d" \
    "$root/dist" \
    "$top/SPECS" "$top/SOURCES" "$top/BUILD" "$top/RPMS" "$top/SRPMS"

install -m 755 "$root/build-rpm/ampdacd" "$stage/usr/bin/ampdacd"
install -m 755 "$root/build-rpm/ampdac-cli" "$stage/usr/bin/ampdac-cli"
install -m 755 "$root/volumio/ampdac/ampdac" "$stage/usr/bin/ampdac"
install -m 755 "$root/build-rpm/libampdac.so" "$stage$libdir/libampdac.so"
install -m 755 "$root/build-rpm/libasound_module_pcm_ampdac.so" \
    "$stage$libdir/alsa-lib/libasound_module_pcm_ampdac.so"
install -m 644 "$root/alsa/50-ampdac.conf" \
    "$stage/usr/share/alsa/alsa.conf.d/50-ampdac.conf"
ln -s ../../usr/share/alsa/alsa.conf.d/50-ampdac.conf \
    "$stage/etc/alsa/conf.d/50-ampdac.conf"
install -m 644 "$root/systemd/ampdac.service" "$root/systemd/ampdac.socket" \
    "$stage/usr/lib/systemd/system/"
install -m 644 "$root/udev/99-ampdac.rules" \
    "$stage/usr/lib/udev/rules.d/99-ampdac.rules"
install -m 644 "$root/wireplumber/50-ampdac.conf" \
    "$stage/usr/share/wireplumber/wireplumber.conf.d/50-ampdac.conf"

cat > "$top/SPECS/ampdac.spec" << 'SPEC'
Name: ampdac
Version: @VERSION@
Release: @RELEASE@
BuildArch: @ARCH@
Summary: userspace UAC2 USB DAC transport
License: MIT
URL: https://github.com/petergross82/libampdac
Requires: systemd
Requires: bash
Recommends: ffmpeg
@REQUIRES@
# The daemon finds libampdac.so through RPATH. Do not turn that into a
# dependency on a separate package.
%global __requires_exclude ^libampdac\\.so
%global debug_package %{nil}
%global _build_id_links none
%global __brp_check_rpaths %{nil}
%global __os_install_post %{nil}

%description
Bit-perfect PCM, native DSD and DoP. ampdacd holds the DAC; players open
the ALSA device ampdac. Includes ampdac show status and ampdac show transport.
Needs glibc 2.34 or newer.

%install
rm -rf %{buildroot}
mkdir -p %{buildroot}
cp -a %{stage}/. %{buildroot}/

%post
if command -v udevadm >/dev/null 2>&1; then
    udevadm control --reload-rules || :
    udevadm trigger --subsystem-match=usb || :
fi
if [ -d /run/systemd/system ] && command -v systemctl >/dev/null 2>&1; then
    systemctl daemon-reload || :
    systemctl enable ampdac.socket >/dev/null 2>&1 || :
    systemctl restart ampdac.socket >/dev/null 2>&1 || :
fi
echo "ampdac: players and 'ampdac show transport' need the audio group."
echo "ampdac: sudo usermod -aG audio \$USER   then log in again."

%preun
if [ -d /run/systemd/system ] && command -v systemctl >/dev/null 2>&1; then
    systemctl stop ampdac.service ampdac.socket >/dev/null 2>&1 || :
fi

%postun
if [ "$1" -eq 0 ]; then
    if [ -d /run/systemd/system ] && command -v systemctl >/dev/null 2>&1; then
        systemctl daemon-reload >/dev/null 2>&1 || :
    fi
    if command -v udevadm >/dev/null 2>&1; then
        udevadm control --reload-rules || :
    fi
fi

%files
%defattr(-,root,root,-)
/usr/bin/ampdac
/usr/bin/ampdac-cli
/usr/bin/ampdacd
%{_libdir}/libampdac.so
%{_libdir}/alsa-lib/libasound_module_pcm_ampdac.so
/usr/share/alsa/alsa.conf.d/50-ampdac.conf
/etc/alsa/conf.d/50-ampdac.conf
/usr/lib/systemd/system/ampdac.service
/usr/lib/systemd/system/ampdac.socket
/usr/lib/udev/rules.d/99-ampdac.rules
/usr/share/wireplumber/wireplumber.conf.d/50-ampdac.conf
SPEC
rpmbuild_bin=$(command -v rpmbuild)
prefix=$(dirname "$(dirname "$rpmbuild_bin")")
elfdeps="$prefix/lib/rpm/elfdeps"
if [ ! -x "$elfdeps" ]; then
    echo "build-rpm.sh: $elfdeps is missing. Install the rpm package." >&2
    exit 1
fi
requires=$("$elfdeps" --requires \
    "$root/build-rpm/ampdacd" \
    "$root/build-rpm/ampdac-cli" \
    "$root/build-rpm/libampdac.so" \
    "$root/build-rpm/libasound_module_pcm_ampdac.so" \
    | grep -v '^libampdac\.so' | sort -u | sed 's/^/Requires: /')
# sed would treat the slash-free lines as the program; patch the marker in python
# so a require name cannot look like a sed expression.
python3 - "$top/SPECS/ampdac.spec" "$version" "$release" "$arch" "$requires" << 'PY'
import pathlib, sys
path, version, release, arch, requires = sys.argv[1:]
file = pathlib.Path(path)
file.write_text(file.read_text()
    .replace("@VERSION@", version)
    .replace("@RELEASE@", release)
    .replace("@ARCH@", arch)
    .replace("@REQUIRES@", requires))
PY

# rpmbuild reads dependency generators from its own prefix. A copy next to
# the binary covers a build host whose /usr/lib/rpm has macros but no elfdeps.
rpmbuild_bin=$(command -v rpmbuild)
prefix=$(dirname "$(dirname "$rpmbuild_bin")")
rpmconfig=$(mktemp -d)
trap 'rm -rf "$stage" "$top" "$rpmconfig"' EXIT
cp -a "$(rpm --eval '%{_rpmconfigdir}')/." "$rpmconfig/"
if [ -d "$prefix/lib/rpm" ]; then
    cp -a "$prefix/lib/rpm/." "$rpmconfig/"
fi
if [ ! -x "$rpmconfig/elfdeps" ]; then
    echo "build-rpm.sh: elfdeps is missing. Install the rpm package." >&2
    exit 1
fi
rpmbuild \
    --define "_topdir $top" \
    --define "_rpmconfigdir $rpmconfig" \
    --define "_fileattrsdir $rpmconfig/fileattrs" \
    --define "stage $stage" \
    --define "_rpmfilename %%{NAME}-%%{VERSION}-%%{RELEASE}.%%{ARCH}.rpm" \
    -bb "$top/SPECS/ampdac.spec"

out="$root/dist/ampdac-${version}-${release}.${arch}.rpm"
cp "$top/RPMS/ampdac-${version}-${release}.${arch}.rpm" "$out"
rpm -q -p "$out" --qf '[%{REQUIRENAME}\n]' | sort -u
rpm -q -p "$out" --qf '[%{FILENAMES}\n]'
echo "$out"
