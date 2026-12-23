# Build both architectures from this single Dockerfile:
#   docker build --build-arg ARCH=aarch64 --target package -t metrics-aarch64 .
#   docker build --build-arg ARCH=armv7hf --target package -t metrics-armv7hf .
#
# Prefer ./build.sh, which does both and collects the .eap files in ./releases.
ARG ARCH=aarch64
ARG SDK_VERSION=12.10.0
ARG UBUNTU_VERSION=24.04
ARG SDK_REPO=axisecp
ARG SDK=acap-native-sdk
# Keep in sync with THIRD_PARTY_NOTICES.md.
# renovate: datasource=github-releases depName=eclipse-paho/paho.mqtt.c extractVersion=^v(?<version>.+)$
ARG PAHO_VERSION=1.3.17

FROM $SDK_REPO/$SDK:$SDK_VERSION-$ARCH-ubuntu$UBUNTU_VERSION AS package
ARG ARCH
ARG PAHO_VERSION

# AXIS OS 13 does not ship libpaho, so it is linked statically. TLS uses the
# device's OpenSSL 3, present on both OS 12 and 13 with a real CA store.
# hadolint ignore=DL3008
RUN apt-get update && \
    apt-get install -y --no-install-recommends cmake && \
    rm -rf /var/lib/apt/lists/*

RUN curl -sSL -o /tmp/paho.tar.gz \
    "https://github.com/eclipse-paho/paho.mqtt.c/archive/refs/tags/v$PAHO_VERSION.tar.gz" && \
    tar xzf /tmp/paho.tar.gz -C /tmp && \
    rm /tmp/paho.tar.gz

WORKDIR /tmp/paho.mqtt.c-${PAHO_VERSION}
RUN . /opt/axis/acapsdk/environment-setup* && \
    cmake -S . -B build \
    -DCMAKE_SYSTEM_NAME=Linux \
    -DCMAKE_FIND_ROOT_PATH="$SDKTARGETSYSROOT" \
    -DCMAKE_FIND_ROOT_PATH_MODE_LIBRARY=ONLY \
    -DCMAKE_FIND_ROOT_PATH_MODE_INCLUDE=ONLY \
    -DPAHO_BUILD_STATIC=TRUE -DPAHO_BUILD_SHARED=FALSE \
    -DPAHO_WITH_SSL=TRUE -DPAHO_ENABLE_TESTING=FALSE \
    -DPAHO_BUILD_SAMPLES=FALSE -DPAHO_HIGH_PERFORMANCE=TRUE && \
    cmake --build build -j"$(nproc)" && \
    cmake --install build --prefix "$SDKTARGETSYSROOT/usr"

COPY app /opt/app/
COPY LICENSE /opt/app/LICENSE
WORKDIR /opt/app
# AXIS OS sends no caching rules with the .js and .css files, so after an update a
# browser could go on using those of the version before. The pages therefore ask
# for them with a fingerprint of the page files behind the name.
RUN v=$(find /opt/app/html -type f | LC_ALL=C sort | xargs cat | md5sum | cut -c1-8) && \
    find /opt/app/html -name '*.html' -exec sed -i -E "s/((href|src)=\"[^\":?#]+\.(js|css))\"/\1?v=$v\"/g" {} + && \
    grep -rqF "?v=$v" /opt/app/html

# Paho is linked statically and uPlot is in the web page, so their notices
# ship in the package's LICENSE.
RUN rule='==============================================================================' && \
    paho="/tmp/paho.mqtt.c-$PAHO_VERSION" && \
    { printf 'THIRD-PARTY SOFTWARE IN THE METRICS ACAP\n\n'; \
      printf 'Apart from the app code (BSD 3-Clause, see LICENSE), the app binary\n'; \
      printf 'contains Eclipse Paho MQTT C %s, used under the Eclipse Distribution\n' "$PAHO_VERSION"; \
      printf 'License 1.0. The web page bundles uPlot, used under the MIT License.\n'; \
      for f in LICENSE NOTICE edl-v10; do \
          printf '\n%s\nEclipse Paho MQTT C: %s\n%s\n\n' "$rule" "$f" "$rule"; \
          cat "$paho/$f" || exit 1; \
      done; \
      printf '\n%s\nuPlot (html/vendor/)\n%s\n\n' "$rule" "$rule"; \
      cat html/vendor/LICENSE; } > THIRD_PARTY_LICENSES.txt && \
    sed -i "s/\"BUILDARCH\"/\"$ARCH\"/" manifest.json && \
    find . -name .DS_Store -delete && \
    # The camera shows only the package's LICENSE, so the third-party
    # licenses go into it, after the app's own license.
    { printf '\n\n==== Third-party software in this package ====\n\n'; \
      cat THIRD_PARTY_LICENSES.txt; } >> LICENSE && rm THIRD_PARTY_LICENSES.txt && \
    . /opt/axis/acapsdk/environment-setup* && acap-build ./

FROM scratch
COPY --from=package /opt/app/*.eap /
