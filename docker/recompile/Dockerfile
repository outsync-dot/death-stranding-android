# Everything Recompile.bat needs: the recompiler (jit/src/bin/llvm_aot.rs) and the NDK's clang and lld.
#   docker build -t ds-recompile -f docker/recompile/Dockerfile .
FROM rust:1-bookworm AS rust

# optional: a filled cargo home (--build-context cargo=<dir>) builds without the network
FROM scratch AS cargo

FROM debian:bookworm-slim AS base
RUN apt-get update && apt-get install -y --no-install-recommends python3 ca-certificates curl unzip && rm -rf /var/lib/apt/lists/*

FROM base AS ndk
RUN mkdir -p /sdk/ndk && cd /sdk/ndk && curl -fsSLo n.zip https://dl.google.com/android/repository/android-ndk-r27d-linux.zip \
 && unzip -q n.zip && mv android-ndk-r27d 27.3.13750724 && rm n.zip

FROM ndk AS clang
RUN cd /sdk/ndk/27.3.13750724/toolchains/llvm/prebuilt/linux-x86_64 && L=sysroot/usr/lib/aarch64-linux-android \
 && mkdir -p /clang/bin /clang/lib/clang/18/lib /clang/$L && cp -a bin/clang bin/clang-18 bin/lld bin/ld.lld /clang/bin/ \
 && cp -a lib/*.so* /clang/lib/ && cp -a lib/clang/18/lib/linux /clang/lib/clang/18/lib/ && cp -a $L/29 /clang/$L/

FROM rust AS tool
ARG CARGO_FLAGS=--locked
COPY --from=cargo / /cargo-home/
COPY jit /src/jit
WORKDIR /src/jit
RUN CARGO_HOME=/cargo-home CARGO_TARGET_DIR=/t cargo build $CARGO_FLAGS --release --config 'profile.release.lto=false' \
      --config 'profile.release.panic="unwind"' --config 'profile.release.codegen-units=16' \
      --config 'profile.release.package.re2-jit.opt-level=2' --bin llvm_aot && cp /t/release/llvm_aot /llvm_aot

FROM base
COPY --from=clang /clang /clang
COPY --from=tool /llvm_aot /usr/local/bin/llvm_aot
COPY docker/recompile/recompile.py /recompile.py
ENTRYPOINT ["python3", "-u", "/recompile.py"]
