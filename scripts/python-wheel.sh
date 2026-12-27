#!/bin/bash
# Packs the Python binding, the shared library of a release build and the licences of the libraries in it into a wheel,
# and tests the installed wheel. The Python it runs needs the packages of scripts/python-wheel.txt.
set -euo pipefail
if [ $# -ne 3 ]; then
	echo "usage: $0 <build folder> <vcpkg triplet> <wheel platform tag>" >&2
	exit 2
fi
cd "$(dirname "$0")/.."
build=$1
triplet=$2
platform=$3
unset PYTHONPATH WELD_LIBRARY

stage=$build/wheel
package=$stage/package
rm -rf "$stage"
mkdir -p "$package"
cp -r bindings/python/{README.md,pyproject.toml,setup.py,src} "$package/"
cp LICENSE "$package/"
cp third_party/zstd/LICENSE "$package/LICENSE-zstd.txt"
for library in blake3 liblzma lz4 xxhash; do
	cp "$build/vcpkg_installed/$triplet/share/$library/copyright" "$package/LICENSE-$library.txt"
done

case $platform in
	win_*) library=weld-1.dll ;;
	macosx_*) library=libweld.1.dylib ;;
	*) library=libweld.so.1 ;;
esac
cp "$build/src/$library" "$package/src/weld/"
[[ $platform != manylinux_* ]] || strip "$package/src/weld/$library"

python -m build --no-isolation --wheel --outdir "$stage/built" "-C--build-option=--plat-name=$platform" "$package"
# These two fail when the library needs a newer system than the wheel's tag names.
case $platform in
	manylinux_*) auditwheel repair --plat "$platform" --only-plat --wheel-dir "$stage/dist" "$stage"/built/*.whl ;;
	macosx_*) MACOSX_DEPLOYMENT_TARGET=$(cut -d_ -f2 <<< "$platform").0 delocate-wheel --require-archs "${platform##*_}" \
		--wheel-dir "$stage/dist" "$stage"/built/*.whl ;;
	*) mv "$stage/built" "$stage/dist" ;;
esac
wheel=$(echo "$stage"/dist/*-"$platform".whl)
# They also copy in libraries that the system does not have, which would come without their licences.
if python -m zipfile -l "$wheel" | grep -E '\.(libs|dylibs)/'; then
	echo "the wheel needs libraries from outside the system" >&2
	exit 1
fi

python -m venv "$stage/test"
if [[ $platform == win_* ]]; then
	installed=$stage/test/Scripts/python
else
	installed=$stage/test/bin/python
fi
"$installed" -m pip install --quiet --no-index "$wheel"
"$installed" -c 'import importlib.metadata, weld; assert weld.version() == importlib.metadata.version("weld-patch")'
"$installed" -m unittest discover -v -s bindings/python/tests
rm -rf "$stage/test"
