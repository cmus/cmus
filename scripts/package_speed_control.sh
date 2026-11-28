#!/bin/sh
set -eu

root_dir=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
build_dir="$root_dir/build"
release_dir="$build_dir/release"
package_name="cmus-speed-control"
maintainer="moisestohias <mousstouhami@gmail.com>"

version=${VERSION:-$(git -C "$root_dir" describe --tags --always)}
version=${version#v}
arch=${ARCH:-$(dpkg --print-architecture)}

stage_dir="$release_dir/${package_name}_${version}_${arch}"
deb_file="$release_dir/${package_name}_${version}_${arch}.deb"
tarball="$release_dir/cmus-${version}.tar.gz"

cd "$root_dir"

printf 'Building cmus %s for %s...\n' "$version" "$arch"
./configure prefix=/usr
make clean
make -j"$(nproc)"

rm -rf "$stage_dir"
mkdir -p "$stage_dir"
make install DESTDIR="$stage_dir"

# Ask dpkg for the runtime dependencies of the binaries and plugins.
shlibdeps_dir="$build_dir/shlibdeps"
rm -rf "$shlibdeps_dir"
mkdir -p "$shlibdeps_dir/debian"
cat > "$shlibdeps_dir/debian/control" <<CONTROL
Source: $package_name
Section: sound
Priority: optional
Maintainer: $maintainer
Standards-Version: 4.6.2

Package: $package_name
Architecture: any
CONTROL

deps=$(
	cd "$shlibdeps_dir"
	dpkg-shlibdeps -O -- \
		"$stage_dir/usr/bin/cmus" \
		"$stage_dir/usr/bin/cmus-remote" \
		"$stage_dir"/usr/lib/cmus/ip/*.so \
		"$stage_dir"/usr/lib/cmus/op/*.so 2>/dev/null |
	sed -n 's/^shlibs:Depends=//p'
)
if [ -z "$deps" ]; then
	deps="libc6, libncursesw6, libasound2t64, libpulse0, libjack-jackd2-0, libmad0, libflac12t64, libvorbisfile3, libopusfile0, libavformat60, libavcodec60, libswresample4, libavutil58"
fi

mkdir -p "$stage_dir/DEBIAN"
cat > "$stage_dir/DEBIAN/control" <<CONTROL
Package: $package_name
Version: $version
Section: sound
Priority: optional
Architecture: $arch
Maintainer: $maintainer
Depends: $deps
Description: lightweight ncurses music player with pitch-invariant speed control
 This fork of cmus adds real-time playback speed control (0.25x to 2.0x)
 using WSOLA time stretching. It supports 16-bit and 32-bit PCM audio,
 including WebM and high-bit-depth FLAC.
CONTROL

rm -f "$deb_file"
dpkg-deb --build --root-owner-group "$stage_dir" "$deb_file"

git archive --format=tar --prefix="cmus-${version}/" HEAD |
	gzip -9 > "$tarball"

(
	cd "$release_dir"
	sha256sum "$(basename "$deb_file")" "$(basename "$tarball")" > SHA256SUMS
)

printf '\nRelease artifacts:\n'
ls -lh "$deb_file" "$tarball" "$release_dir/SHA256SUMS"
