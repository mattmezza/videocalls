FROM alpine:3.23@sha256:469c9ea410b9215eaee7976ba6c0639039b444be8e5d638f7abbada189971eb2 AS builder
ARG VERSION=0.1.0-dev
RUN apk add --no-cache build-base ca-certificates cmake curl linux-headers perl python3 tar unzip
WORKDIR /src
COPY Makefile ./
COPY scripts/fetch-deps.sh scripts/dependencies.lock scripts/
RUN make build/openssl-install/lib/libssl.a JOBS=4
COPY . .
RUN make all STATIC=1 VERSION="$VERSION" JOBS=4 && \
    ./build/videocalls version && \
    mkdir -p /video-data && chown 65532:65532 /video-data

FROM scratch
COPY --from=builder /src/build/videocalls /usr/local/bin/videocalls
COPY --from=builder /src/LICENSE /usr/share/licenses/videocalls/LICENSE
COPY --from=builder /src/licenses /usr/share/licenses/videocalls/
COPY --chown=65532:65532 --from=builder /video-data /var/lib/videocalls
USER 65532:65532
WORKDIR /var/lib/videocalls
EXPOSE 8443/tcp 3478/udp 5349/tcp 40000-40511/udp 42000-42511/udp
ENTRYPOINT ["/usr/local/bin/videocalls"]
CMD ["serve", "--config", "/etc/videocalls/config.json"]
