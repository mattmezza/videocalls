FROM alpine:3.23@sha256:469c9ea410b9215eaee7976ba6c0639039b444be8e5d638f7abbada189971eb2 AS builder
ARG VERSION=0.1.0-dev
RUN apk add --no-cache build-base ca-certificates cmake curl linux-headers perl python3 tar unzip \
    clang21=21.1.2-r2 compiler-rt=21.1.2-r0 musl-dev=1.2.5-r24
ENV CC=clang CXX=clang++
WORKDIR /src
COPY Makefile ./
COPY scripts/fetch-deps.sh scripts/dependencies.lock scripts/effects.lock scripts/
RUN make build/openssl-install/lib/libssl.a JOBS=4
COPY . .
RUN make all STATIC=1 VERSION="$VERSION" JOBS=4 \
    CMAKE_ARGS='-DVC_LINK_MAP=ON -DCMAKE_EXE_LINKER_FLAGS=--rtlib=compiler-rt' && \
    grep -q 'clang_rt\.crtbegin' build/native/videocalls.link.map && \
    ! grep -Eq 'libgcc(_eh|_s)?\.(a|so)|libstdc\+\+\.(a|so)|/gcc/[^ ]*/crt(begin|end)' build/native/videocalls.link.map && \
    ctest --test-dir build/native -R '^rtp$' --output-on-failure && \
    ./build/videocalls version && \
    mkdir -p /video-data && chown 65532:65532 /video-data

FROM scratch
ARG VERSION=0.1.0-dev
LABEL org.opencontainers.image.source="https://github.com/mattmezza/videocalls" \
      org.opencontainers.image.title="videocalls" \
      org.opencontainers.image.description="Self-hosted WebRTC calls and screen sharing" \
      org.opencontainers.image.licenses="MIT" \
      org.opencontainers.image.version="$VERSION"
COPY --from=builder /src/build/videocalls /usr/local/bin/videocalls
COPY --from=builder /src/LICENSE /usr/share/licenses/videocalls/LICENSE
COPY --from=builder /src/licenses /usr/share/licenses/videocalls/
COPY --chown=65532:65532 --from=builder /video-data /var/lib/videocalls
USER 65532:65532
WORKDIR /var/lib/videocalls
EXPOSE 8443/tcp 3478/udp 5349/tcp 40000-40511/udp 42000-42511/udp
ENTRYPOINT ["/usr/local/bin/videocalls"]
CMD ["serve", "--config", "/etc/videocalls/config.json"]
