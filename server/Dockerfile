FROM rust:1-slim-trixie AS build
WORKDIR /app
COPY Cargo.toml Cargo.lock ./
COPY src ./src
RUN cargo build --release --locked

FROM debian:trixie-slim
COPY --from=build /app/target/release/timelapse-server /usr/local/bin/timelapse-server
ENV UPLOADS_DIR=/uploads \
    CONFIG_FILE=/config/config.yaml \
    LISTEN_ADDR=0.0.0.0:9090
EXPOSE 9090
CMD ["timelapse-server"]
