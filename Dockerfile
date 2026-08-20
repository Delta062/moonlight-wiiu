# 20260503 ships mbedtls 2.28.8 (the classic cipher API used by PlatformCrypto.c).
# The older 20240220 image ships mbedtls 2.28.3, which lacks the PSA crypto
# symbols that moonlight-common-c's PSA rewrite requires.
FROM devkitpro/devkitppc:20260503

# build latest wut from source
RUN \
mkdir wut && \
cd wut && \
git init . && \
git remote add origin https://github.com/devkitPro/wut.git && \
git fetch --depth 1 origin c1115e51bb16979a04463e2bf2ebc4369a013e67 && \
git checkout FETCH_HEAD
WORKDIR /wut
RUN make -j$(nproc)
RUN make install

WORKDIR /project
