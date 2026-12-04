# NDSRC build environment: PSP toolchain (pspdev) + Python for the translator.
#   docker build -t ndsrc docker
#   docker run --rm -v "${PWD}:/work" ndsrc python3 -m ndsrc build games/A2DE
FROM pspdev/pspdev:latest
RUN apk add --no-cache python3 py3-pip make git && \
    pip3 install --break-system-packages "ndspy>=4.0"
WORKDIR /work
