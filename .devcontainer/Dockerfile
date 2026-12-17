# The tools of CI's Linux jobs, with weld's vcpkg dependencies built ahead into a binary cache, so that configuring a
# preset restores them instead of building them. Build it from the repository's root: the context needs vcpkg.json.
FROM fedora:44

RUN dnf -y install gcc-c++ libstdc++-static clang clang-tools-extra compiler-rt llvm lld gdb git ninja-build ccache \
		curl zip unzip tar pkgconf python3 diffutils \
	&& dnf clean all

RUN name=cmake-4.5.0-linux-x86_64 \
	&& curl -fsSL -o /tmp/cmake.tar.gz "https://github.com/Kitware/CMake/releases/download/v4.5.0/$name.tar.gz" \
	&& echo "81f0d5b0960fb6adc8197030ffc827fba937640d51e73e39e0e9e40d88c66f6f  /tmp/cmake.tar.gz" | sha256sum -c - \
	&& tar -xzf /tmp/cmake.tar.gz -C /opt && mv "/opt/$name" /opt/cmake && rm /tmp/cmake.tar.gz
ENV PATH=/opt/cmake/bin:$PATH \
	VCPKG_ROOT=/opt/vcpkg \
	VCPKG_DEFAULT_BINARY_CACHE=/opt/vcpkg-cache

COPY vcpkg.json /tmp/weld/vcpkg.json
RUN baseline=$(sed -n 's/.*"builtin-baseline": *"\([0-9a-f]*\)".*/\1/p' /tmp/weld/vcpkg.json) \
	&& git clone --quiet https://github.com/microsoft/vcpkg /opt/vcpkg \
	&& git -C /opt/vcpkg checkout --quiet "$baseline" \
	&& /opt/vcpkg/bootstrap-vcpkg.sh -disableMetrics \
	&& mkdir -p /opt/vcpkg-cache \
	&& /opt/vcpkg/vcpkg install --x-manifest-root=/tmp/weld --x-install-root=/tmp/installed --triplet=x64-linux \
		--x-feature=tests \
	&& rm -rf /tmp/weld /tmp/installed /opt/vcpkg/buildtrees /opt/vcpkg/downloads /opt/vcpkg/packages

# Any user may build: the dev container maps its user to the host's, and a plain docker run may pass --user.
RUN useradd --create-home --uid 1000 dev && chmod -R a+rwX /opt/vcpkg /opt/vcpkg-cache \
	&& git config --system --add safe.directory '*'
ENV CMAKE_C_COMPILER_LAUNCHER=ccache \
	CMAKE_CXX_COMPILER_LAUNCHER=ccache \
	CCACHE_DIR=/tmp/ccache
USER dev
