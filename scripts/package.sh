#!/bin/bash
# Packs the weld tool of a release build with the licences of the libraries in it, and tests the packed tool.
set -euo pipefail
if [ $# -ne 3 ]; then
	echo "usage: $0 <build folder> <vcpkg triplet> <platform>" >&2
	exit 2
fi
cd "$(dirname "$0")/.."
build=$1
triplet=$2
platform=$3

tool=weld
[[ $platform != windows-* ]] || tool=weld.exe
version=$("$build/tools/weld/$tool" --version | tr -d '\r')
version=${version#weld }
name=weld-$version-$platform
stage=$build/package

rm -rf "$stage"
mkdir -p "$stage/$name/licences"
cp LICENSE "$stage/$name/"
cp third_party/zstd/LICENSE "$stage/$name/licences/zstd.txt"
for library in blake3 liblzma lz4 xxhash; do
	cp "$build/vcpkg_installed/$triplet/share/$library/copyright" "$stage/$name/licences/$library.txt"
done
if [[ $platform == windows-* ]]; then
	cp "$build/tools/weld/$tool" "$stage/$name/"
else
	strip -o "$stage/$name/$tool" "$build/tools/weld/$tool"
fi
if [[ $platform == macos-* ]]; then
	# Stripping breaks the signature the linker made, and Apple silicon does not start a program without one.
	codesign --force --sign - "$stage/$name/$tool"
	if otool -L "$stage/$name/$tool" | tail -n +2 | grep -v '^[[:space:]]*/usr/lib/'; then
		echo "the program needs libraries from outside the system" >&2
		exit 1
	fi
fi

cmake "-DWELD=$PWD/$stage/$name/$tool" "-DVERSION=$version" "-DDATA=$PWD/tests/data" "-DCORPUS=$PWD/tests/fuzz/corpus" \
	"-DWORK=$PWD/$stage/test" -P tests/tool/run.cmake
rm -rf "$stage/test"

cd "$stage"
if [[ $platform == windows-* ]]; then
	cmake -E tar cf "$name.zip" --format=zip "$name"
else
	cmake -E tar czf "$name.tar.gz" "$name"
fi
