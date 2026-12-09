# ClusterFuzzLite build image for the JPDFium native bridge.
#
# The bridge links the prebuilt PDFium fork, so the image needs the same native
# dependencies as the GitHub fuzz workflow. Source is copied in by the action;
# qpdf 12 is built in build.sh so it shares the fuzzer's libc++ ABI.
FROM gcr.io/oss-fuzz-base/base-builder

RUN apt-get update && apt-get install -y --no-install-recommends \
    ca-certificates \
    cmake \
    curl \
    fonts-dejavu-core \
    git \
    libfreetype6-dev \
    libharfbuzz-dev \
    libicu-dev \
    libjpeg-dev \
    libpcre2-dev \
    libpugixml-dev \
    libqpdf-dev \
    libunibreak-dev \
    ninja-build \
    pkg-config \
    unzip \
    xz-utils \
    zip \
    zlib1g-dev \
 && rm -rf /var/lib/apt/lists/*

COPY . $SRC/jpdfium
WORKDIR $SRC/jpdfium

COPY .clusterfuzzlite/build.sh $SRC/
