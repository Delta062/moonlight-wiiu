# 20260503 ships mbedtls 2.28.8 (the classic cipher API used by PlatformCrypto.c).
# The older 20240220 image ships mbedtls 2.28.3, which lacks the PSA crypto
# symbols that moonlight-common-c's PSA rewrite requires.
FROM devkitpro/devkitppc:20260503

# build wut from source.
# 47ae413 (2026-08-01) includes the wutnewlib unified-threading-syscall
# rewrite (afa43f6) required by the newer newlib in the 20260503 image;
# the previously pinned c1115e5 fails to compile against it.
RUN \
mkdir wut && \
cd wut && \
git init . && \
git remote add origin https://github.com/devkitPro/wut.git && \
git fetch --depth 1 origin 47ae4139085fa2224655b63fa6c9916eeda716d3 && \
git checkout FETCH_HEAD
WORKDIR /wut
RUN make -j$(nproc)
RUN make install

WORKDIR /project
