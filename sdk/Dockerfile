# SPDX-License-Identifier: Apache-2.0
# Reproducible app build environment: Zephyr SDK toolchain + pkgtool.
#   docker build -t mcui-sdk sdk/
#   docker run --rm -v $PWD:/work mcui-sdk sdk/build-app.sh apps/cluster build/edk
FROM ghcr.io/zephyrproject-rtos/ci:v0.28.0
RUN pip3 install --no-cache-dir cryptography
ENV ZEPHYR_SDK_INSTALL_DIR=/opt/toolchains/zephyr-sdk-0.17.0
WORKDIR /work
