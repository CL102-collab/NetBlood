# syntax=docker/dockerfile:1
# Build each AppImage in its target architecture's Debian 12 userspace.
# Docker's binfmt/QEMU support is needed for the ARM and i386 matrix entries.
FROM debian:12-slim AS build-deps
ENV DEBIAN_FRONTEND=noninteractive
RUN --mount=type=secret,id=proxy_ca,mode=0444 \
    if [ -s /run/secrets/proxy_ca ]; then \
        printf 'Acquire::https::CaInfo "/run/secrets/proxy_ca";\n' > /etc/apt/apt.conf.d/99build-ca; \
        sed -i 's|http://|https://|g' /etc/apt/sources.list.d/debian.sources; \
    fi && apt-get update && apt-get install -y --no-install-recommends \
    build-essential ca-certificates curl file git nasm patchelf \
    pkg-config python3 python3-pil qemu-user \
    libasound2-dev libatk-adaptor libcanberra-gtk-module libflac-dev \
    libgail-common libgtk2.0-dev libsdl2-dev libvpx-dev \
    libvulkan-dev libgl1 && rm -rf /var/lib/apt/lists/* /etc/apt/apt.conf.d/99build-ca

FROM build-deps AS build
WORKDIR /src
COPY Common.mak GNUmakefile README.md AUTHORS.md nblood.pk3 dn64widescreen.pk3 ./
COPY docs/rednukem-networking.md docs/
COPY --exclude=**/netmaster_defaults.generated.h source/ source/
COPY package/ package/
COPY platform/ platform/
ARG PACKAGE_GAME=netblood
ARG CPU_BASELINE=standard
ARG BUILD_JOBS=2
ARG APPIMAGE_VERSION
ARG NETBLOOD_REVISION
ARG NETBLOOD_SOURCE_URL
ARG SOURCE_DATE_EPOCH
ENV APPIMAGE_VERSION=${APPIMAGE_VERSION} NETBLOOD_REVISION=${NETBLOOD_REVISION} \
    NETBLOOD_SOURCE_URL=${NETBLOOD_SOURCE_URL} SOURCE_DATE_EPOCH=${SOURCE_DATE_EPOCH}
RUN --mount=type=secret,id=proxy_ca,mode=0444 \
    --mount=type=secret,id=NBLOOD_GAMENAME,env=NBLOOD_GAMENAME \
    --mount=type=secret,id=NBLOOD_CIPHER,env=NBLOOD_CIPHER \
    --mount=type=secret,id=REDNUKEM_GAMENAME,env=REDNUKEM_GAMENAME \
    --mount=type=secret,id=REDNUKEM_CIPHER,env=REDNUKEM_CIPHER \
    if [ -s /run/secrets/proxy_ca ]; then export CURL_CA_BUNDLE=/run/secrets/proxy_ca; fi; \
    python3 platform/ci/write-master-registration.py && \
    unset NBLOOD_GAMENAME NBLOOD_CIPHER REDNUKEM_GAMENAME REDNUKEM_CIPHER && \
    APPIMAGE_COMPAT_CHECK_DIR=/compat \
        platform/ci/linux-build.sh "${CPU_BASELINE}" /out "${BUILD_JOBS}" "${PACKAGE_GAME}" && \
    rm -f source/build/include/netmaster_defaults.generated.h

# Exercise the exact packaged AppDir on the oldest supported userspace.
FROM ubuntu:16.04@sha256:1f1a2d56de1d604801a9671f301190704c25d604a416f59e03c04f5c6ffee0d6 AS xenial-check
ARG PACKAGE_GAME=netblood
COPY --from=build /out/ /out/
RUN --mount=from=build,source=/compat/squashfs-root,target=/appimage \
    set -eu; \
    test "$(getconf GNU_LIBC_VERSION)" = 'glibc 2.23'; \
    case "$PACKAGE_GAME" in \
        netblood) executable=nblood ;; \
        rednukem) executable=rednukem ;; \
        *) exit 2 ;; \
    esac; \
    if ! LD_BIND_NOW=1 SDL_VIDEODRIVER=dummy SDL_AUDIODRIVER=dummy \
        timeout 90 /appimage/AppRun -dedicated '-?' > /tmp/appimage-help.log 2>&1 \
        || ! grep -Fq "Usage: $executable " /tmp/appimage-help.log; then \
        cat /tmp/appimage-help.log; \
        echo 'AppImage failed the Ubuntu 16.04 startup check.' >&2; \
        exit 1; \
    fi; \
    echo "Verified $executable AppImage startup on Ubuntu 16.04."

FROM scratch AS artifact
COPY --from=xenial-check /out/ /
