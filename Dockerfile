FROM ubuntu:22.04 AS sdk

ARG DEBIAN_FRONTEND=noninteractive
ENV TZ=Etc/UTC

# Install required packages and dependencies
RUN apt-get update && apt-get install -y \
	cmake \
	ccache \
	make \
	xz-utils \
	expect \
	git \
	ninja-build \
	python2 \
	unzip \
	aria2 \
	&& rm -rf /var/lib/apt/lists/*

# Some of the Samsung Tizen scripts refer to `python`, but Ubuntu only provides `/usr/bin/python2`
RUN ln -sf /usr/bin/python2 /usr/bin/python

# Create a non-root user and set up the working directory
RUN useradd -m -s /bin/bash moonlight
USER moonlight
WORKDIR /home/moonlight
RUN mkdir -p /home/moonlight/moonlight-tizen

# Install Tizen Studio CLI and configure the toolchain path
RUN aria2c -x 5 -s 5 -o web-cli_Tizen_Studio_6.1_ubuntu-64.bin 'https://download.tizen.org/sdk/Installer/tizen-studio_6.1/web-cli_Tizen_Studio_6.1_ubuntu-64.bin'
RUN chmod a+x web-cli_Tizen_Studio_6.1_ubuntu-64.bin
RUN ./web-cli_Tizen_Studio_6.1_ubuntu-64.bin --accept-license /home/moonlight/tizen-studio
ENV PATH=/home/moonlight/tizen-studio/tools/ide/bin:/home/moonlight/tizen-studio/tools:${PATH}

# Install the Samsung TV SDK extensions and the Samsung Certificate Extension.
# These packages provide the TV platform, Web App Development tools, and TV resources.
RUN package-manager-cli install --accept-license --no-java-check \
	"TV-SAMSUNG-Public,TV-SAMSUNG-Public-WebAppDevelopment,TV-SAMSUNG-Extension-Tools,TV-SAMSUNG-Extension-Resources" && \
	package-manager-cli install --accept-license --no-java-check "Samsung Certificate Extension" && \
	CERT_MANAGER="/home/moonlight/tizen-studio/tools/certificate-manager/certificate-manager" && \
	test -x "$CERT_MANAGER" && \
	AUTHOR_CA="$(find /home/moonlight/tizen-studio -type f -name vd_tizen_dev_author_ca.cer -print -quit)" && \
	PARTNER_CA="$(find /home/moonlight/tizen-studio -type f -name vd_tizen_dev_partner2.crt -print -quit)" && \
	test -n "$AUTHOR_CA" && test -f "$AUTHOR_CA" && \
	test -n "$PARTNER_CA" && test -f "$PARTNER_CA" && \
	mkdir -p /home/moonlight/certificate-authorities && \
	cp "$AUTHOR_CA" /home/moonlight/certificate-authorities/vd_tizen_dev_author_ca.cer && \
	cp "$PARTNER_CA" /home/moonlight/certificate-authorities/vd_tizen_dev_partner2.crt && \
	echo "Samsung Certificate Extension installed: $CERT_MANAGER" && \
	echo "Author CA: $AUTHOR_CA" && \
	echo "Partner distributor CA: $PARTNER_CA" && \
	ls -l /home/moonlight/certificate-authorities

FROM sdk AS base

# Install Samsung Emscripten SDK and configure Java path for closure compiler
RUN aria2c -x 5 -s 5 -o emscripten-1.39.4.7-linux64.zip 'https://developer.samsung.com/smarttv/file/a5013a65-af11-4b59-844f-2d34f14d19a9'
RUN unzip emscripten-1.39.4.7-linux64.zip

# Replace deprecated OpenSSL download URL in Emscripten SDK ports to prevent build failure caused by invalid upstream path
RUN sed -i 's|https://www.openssl.org/source/old/1.1.1/openssl-|https://github.com/openssl/openssl/releases/download/OpenSSL_1_1_1d/openssl-|g' \
/home/moonlight/emscripten-release-bundle/emsdk/fastcomp/emscripten/tools/ports/tizen/ssl.py
RUN sed -i 's|https://www.openssl.org/source/old/1.1.1/openssl-|https://github.com/openssl/openssl/releases/download/OpenSSL_1_1_1d/openssl-|g' \
/home/moonlight/emscripten-release-bundle/emsdk/fastcomp/emscripten/tools/ports/tizen/crypto.py

# Activate the Emscripten SDK to set up the environment variables for compiling the application
WORKDIR emscripten-release-bundle/emsdk
RUN ./emsdk activate latest-fastcomp

# Build FFmpeg before copying the application sources so Docker can cache this dependency layer.
WORKDIR /home/moonlight
COPY --chown=moonlight scripts/build-ffmpeg.sh ./build-ffmpeg.sh
RUN bash build-ffmpeg.sh

# Copy only the backend files required for compiling the application
COPY --chown=moonlight CMakeLists.txt ./moonlight-tizen/
COPY --chown=moonlight h264bitstream ./moonlight-tizen/h264bitstream/
COPY --chown=moonlight libgamestream ./moonlight-tizen/libgamestream/
COPY --chown=moonlight moonlight-common-c ./moonlight-tizen/moonlight-common-c/
COPY --chown=moonlight opus ./moonlight-tizen/opus/
COPY --chown=moonlight ports ./moonlight-tizen/ports/ 
COPY --chown=moonlight wasm/*.c ./moonlight-tizen/wasm/
COPY --chown=moonlight wasm/*.cpp ./moonlight-tizen/wasm/
COPY --chown=moonlight wasm/*.hpp ./moonlight-tizen/wasm/
COPY --chown=moonlight wasm/dispatcher ./moonlight-tizen/wasm/dispatcher/
COPY --chown=moonlight tools/patch-embind-string.js ./moonlight-tizen/tools/
RUN /home/moonlight/emscripten-release-bundle/emsdk/node/12.9.1_64bit/bin/node moonlight-tizen/tools/patch-embind-string.js /home/moonlight/emscripten-release-bundle/emsdk/fastcomp/emscripten/src/embind/embind.js

# Share the debug switch with the native C/C++ build as well as the frontend.
ARG DEBUG_MODE=false

RUN cmake \
	-DCMAKE_TOOLCHAIN_FILE=/home/moonlight/emscripten-release-bundle/emsdk/fastcomp/emscripten/cmake/Modules/Platform/Emscripten.cmake \
	-DCMAKE_C_COMPILER_LAUNCHER=ccache \
	-DCMAKE_CXX_COMPILER_LAUNCHER=ccache \
	-DMOONLIGHT_DEBUG_MODE=${DEBUG_MODE} \
	-DFFMPEG_ROOT=/home/moonlight/ffmpeg-install \
	-G Ninja \
	-S moonlight-tizen \
	-B build
RUN --mount=type=cache,target=/home/moonlight/.ccache,uid=1000,gid=1000 \
	--mount=type=cache,target=/home/moonlight/.emscripten_cache,uid=1000,gid=1000 \
	--mount=type=cache,target=/home/moonlight/.emscripten_ports,uid=1000,gid=1000 \
	CCACHE_DIR=/home/moonlight/.ccache cmake --build build

# Copy the remaining frontend files required for packaging the application
COPY --chown=moonlight res/ ./moonlight-tizen/res/
COPY --chown=moonlight wasm/index.html ./moonlight-tizen/wasm/
COPY --chown=moonlight wasm/platform/ ./moonlight-tizen/wasm/platform/
COPY --chown=moonlight wasm/static/ ./moonlight-tizen/wasm/static/
COPY --chown=moonlight .gi[t]/ ./moonlight-tizen/.git/

# The following steps inject build metadata into the application such as build type, short commit SHA, and repository information by replacing placeholders in the `wasm/platform/index.js` file.
# Only builds published by the stable-release workflow are treated as official; all other builds are marked experimental.
ARG BUILD_TYPE=release
ARG OFFICIAL_RELEASE=false
ARG LOG_SHOW_PRIVATE_DATA=false
ARG REPO_OWNER
ARG REPO_NAME
RUN \
    # Always inject the build type, repo owner, and repo name regardless of the build type
	sed -i "s/__BUILD_TYPE__/$BUILD_TYPE/g" moonlight-tizen/wasm/platform/index.js && \
    sed -i "s/var DEBUG_MODE = false;/var DEBUG_MODE = $DEBUG_MODE;/" moonlight-tizen/wasm/platform/index.js && \
    sed -i "s/var SERVICE_DEBUG_MODE = false;/var SERVICE_DEBUG_MODE = $DEBUG_MODE;/" moonlight-tizen/res/service/service.js && \
    sed -i "s/var LOG_SHOW_PRIVATE_DATA = false;/var LOG_SHOW_PRIVATE_DATA = (DEBUG_MODE \\&\\& $LOG_SHOW_PRIVATE_DATA);/" moonlight-tizen/wasm/platform/index.js && \
    sed -i "s/__OFFICIAL_RELEASE__/$OFFICIAL_RELEASE/g" moonlight-tizen/wasm/platform/index.js && \
    if [ -n "$REPO_OWNER" ]; then \
        sed -i "s/__REPO_OWNER__/$REPO_OWNER/g" moonlight-tizen/wasm/platform/index.js; \
    fi && \
    if [ -n "$REPO_NAME" ]; then \
        sed -i "s/__REPO_NAME__/$REPO_NAME/g" moonlight-tizen/wasm/platform/index.js; \
    fi && \
	echo "Injected base metadata: build type ($BUILD_TYPE), repo owner ($REPO_OWNER), repo name ($REPO_NAME)"; \
    \
    # Inject the short commit SHA into every non-official build for runtime identification
    if [ "$OFFICIAL_RELEASE" != "true" ]; then \
        SHORT_SHA=""; \
        if [ -d "moonlight-tizen/.git" ]; then \
            SHORT_SHA=$(git -C moonlight-tizen rev-parse --short HEAD); \
        fi; \
        if [ -n "$SHORT_SHA" ]; then \
            sed -i "s/__BUILD_COMMIT__/$SHORT_SHA/g" moonlight-tizen/wasm/platform/index.js; \
        fi; \
        echo "Injected experimental commit hash ($SHORT_SHA)"; \
    else \
        echo "Official release build, skipping commit hash injection."; \
    fi && \
    /home/moonlight/emscripten-release-bundle/emsdk/node/12.9.1_64bit/bin/node --check moonlight-tizen/wasm/platform/index.js

RUN cmake --install build --prefix build
RUN cp moonlight-tizen/res/icon.png build/widget/

# Inject Game Mode metadata into the Tizen config.xml file, which is required for building the ForceGM variant later
ARG FORCE_GAME_MODE=false
RUN if [ "$FORCE_GAME_MODE" = "true" ]; then \
		sed -i 's|<tizen:metadata key="http://samsung.com/tv/metadata/use.voiceguide"|<tizen:metadata key="http://samsung.com/tv/metadata/use.game.mode" value="true"/>\\n    <tizen:metadata key="http://samsung.com/tv/metadata/use.voiceguide"|' build/widget/config.xml && \
		grep -q 'use.game.mode' build/widget/config.xml && \
		echo "Game Mode metadata injected into config.xml (ForceGM variant)"; \
	else \
		echo "No Game Mode metadata injected into config.xml (Standard variant)"; \
	fi

# Keep the compiled Web application as files. The hybrid WGT is created and signed
# once, after the native service TPK has been built, by Tizen Core CLI in CI.

# Clean up unnecessary files to reduce image size
RUN find build -mindepth 1 -maxdepth 1 ! -name widget -exec rm -rf {} + && \
	rm -rf \
	moonlight-tizen \
	web-cli_Tizen_Studio_6.1_ubuntu-64.bin \
	tizen-package-expect.sh \
	.package-manager \
	emscripten-1.39.4.7-linux64.zip \
	emscripten-release-bundle \
	.emscripten \
	.emscripten_cache \
	.emscripten_cache.lock \
	.emscripten_ports \
	.emscripten_sanity \
	ffmpeg-4.4.8 \
	ffmpeg-install \
	ffmpeg-download \
	build-ffmpeg.sh

# Use a multi-stage build to reclaim space from deleted files
FROM ubuntu:22.04
COPY --from=base / /
USER moonlight
WORKDIR /home/moonlight

# Add Tizen Studio tools to PATH environment variable
ENV PATH=/home/moonlight/tizen-studio/tools/ide/bin:/home/moonlight/tizen-studio/tools:${PATH}
