# Linux release build image for every GBA title. tools/linux_container.py
# builds it when it is missing; docs/LINUX_RELEASE.md describes its use.
#
# Ubuntu 22.04 (glibc 2.35) is the oldest supported system, so it sets the
# compiler and the C library. Changing the pinned base or the package list is a
# deliberate toolchain change.
FROM ubuntu:22.04@sha256:f8094bc50f643efc04935a4bc01e4050c7e117cfaefc6653c8215aa876f7762f

ENV DEBIAN_FRONTEND=noninteractive
# Development packages below are what SDL needs to find its audio, video and
# input backends. SDL opens those system libraries at run time.
RUN apt-get update && apt-get install -y --no-install-recommends \
    binutils \
    ca-certificates \
    ccache \
    curl \
    file \
    g++-12 \
    gcc-12 \
    git \
    libasound2-dev \
    libdbus-1-dev \
    libdecor-0-dev \
    libdrm-dev \
    libegl-dev \
    libgbm-dev \
    libgl-dev \
    libgles-dev \
    libibus-1.0-dev \
    libpipewire-0.3-dev \
    libpulse-dev \
    libudev-dev \
    libwayland-dev \
    libx11-dev \
    libxcursor-dev \
    libxext-dev \
    libxfixes-dev \
    libxi-dev \
    libxkbcommon-dev \
    libxrandr-dev \
    libxss-dev \
    make \
    ninja-build \
    pkg-config \
    python3.11 \
    wayland-protocols \
    xz-utils \
  && rm -rf /var/lib/apt/lists/*

# The engine needs CMake 3.24; Ubuntu 22.04 has 3.22.
RUN curl -fsSL -o /tmp/cmake.tar.gz https://github.com/Kitware/CMake/releases/download/v3.31.10/cmake-3.31.10-linux-x86_64.tar.gz \
  && echo "3cb3dd247b6a1de2d0f4b20c6fd4326c9024e894cebc9dc8699758887e566ca7  /tmp/cmake.tar.gz" | sha256sum -c - \
  && tar xzf /tmp/cmake.tar.gz -C /usr/local --strip-components=1 --no-same-owner && rm /tmp/cmake.tar.gz

ENV CC=gcc-12 CXX=g++-12
COPY packaging/linux/install-static-libraries.sh /tmp/install-static-libraries.sh
RUN sh /tmp/install-static-libraries.sh /opt/recomp-release && rm /tmp/install-static-libraries.sh

WORKDIR /work
