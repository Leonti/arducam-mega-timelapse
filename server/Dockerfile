FROM rust:1-slim-trixie AS build
WORKDIR /app
COPY Cargo.toml Cargo.lock ./
COPY src ./src
# The downloaded crates and target/ are build cache mounts, which outlive this
# layer. So a code change recompiles this crate rather than every dependency,
# and so does a new base image with the same Rust version. A new Rust release,
# or `docker builder prune` (which empties the cache), means a full build. The
# binary is copied out because the mounts aren't part of the image.
RUN --mount=type=cache,id=timelapse-server-cargo-registry,target=/usr/local/cargo/registry,sharing=locked \
    --mount=type=cache,id=timelapse-server-cargo-target,target=/app/target,sharing=locked \
    cargo build --release --locked \
    && cp target/release/timelapse-server /usr/local/bin/

FROM debian:trixie-slim
COPY --from=build /usr/local/bin/timelapse-server /usr/local/bin/timelapse-server
ENV UPLOADS_DIR=/uploads \
    CONFIG_FILE=/config/config.yaml \
    LISTEN_ADDR=0.0.0.0:9090
EXPOSE 9090
CMD ["timelapse-server"]
