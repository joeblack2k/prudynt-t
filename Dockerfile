FROM --platform=linux/amd64 debian:bookworm-slim

ENV DEBIAN_FRONTEND=noninteractive

RUN apt-get update && \
    apt-get install -y --no-install-recommends --no-install-suggests \
    autoconf automake build-essential bc bison cpio curl file flex git \
    libncurses-dev libtool make meson ninja-build pkg-config rsync unzip wget \
    whiptail gcc lzop u-boot-tools ca-certificates cmake && \
    rm -rf /var/lib/apt/lists/*

ENV TOOLCHAIN_URL=https://github.com/themactep/thingino-firmware/releases/download/toolchain-x86_64/thingino-toolchain-x86_64_xburst1_4_4_musl_gcc14-linux-mipsel.tar.gz
ENV TOOLCHAIN_DIR=/opt/mipsel-thingino-linux-musl_sdk-buildroot

RUN mkdir -p /opt && \
    cd /opt && \
    wget "$TOOLCHAIN_URL" -O thingino-toolchain.tar.gz && \
    tar -xf thingino-toolchain.tar.gz && \
    cd mipsel-thingino-linux-musl_sdk-buildroot && \
    ./relocate-sdk.sh

ENV PATH="${TOOLCHAIN_DIR}/bin:${PATH}"
ENV CC="${TOOLCHAIN_DIR}/bin/mipsel-linux-gcc"
ENV CXX="${TOOLCHAIN_DIR}/bin/mipsel-linux-g++"

ARG TARGET=T31
ARG BUILD_TYPE=dynamic

ENV TARGET=${TARGET}
ENV BUILD_TYPE=${BUILD_TYPE}

COPY . /deps

WORKDIR /deps

RUN bash -lc 'case "$BUILD_TYPE" in \
      static) SUFFIX="-static" ;; \
      hybrid) SUFFIX="-hybrid" ;; \
      *) SUFFIX="" ;; \
    esac && \
    PRUDYNT_CROSS="${TOOLCHAIN_DIR}/bin/mipsel-linux-" ./build.sh deps "$TARGET" "$SUFFIX"'

CMD bash -lc 'case "$BUILD_TYPE" in \
      static) SUFFIX="-static" ;; \
      hybrid) SUFFIX="-hybrid" ;; \
      *) SUFFIX="" ;; \
    esac && \
    mkdir -p /out && \
    PRUDYNT_CROSS="${TOOLCHAIN_DIR}/bin/mipsel-linux-" ./build.sh prudynt "$TARGET" "$SUFFIX" && \
    cp -v bin/prudynt "/out/prudynt-${TARGET}-${BUILD_TYPE}"'
