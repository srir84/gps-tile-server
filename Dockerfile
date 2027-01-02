# Multi-stage Dockerfile for gpstiles: <= 512 KiB stripped C11 binary + zlib1g only.
# Quick demo (2M synthetic timed global flights):
#   docker build -t gpstiles . && docker run --rm -p 127.0.0.1:8080:8080 gpstiles
# Serve your own .gpt2 datasets (probe readiness at GET /healthz):
#   docker run --rm -p 127.0.0.1:8080:8080 -v "$PWD/datasets:/data:ro" gpstiles \
#     serve --host 0.0.0.0 --port 8080 /data/my-data.gpt2
# With -p 8080:8080 everybody in your networks reaches it, without a login.

FROM debian:bookworm-slim AS builder
RUN apt-get update && \
    apt-get install -y --no-install-recommends gcc libc6-dev make python3 zlib1g-dev && \
    rm -rf /var/lib/apt/lists/*
WORKDIR /src
COPY Makefile ./
COPY src ./src
COPY www ./www
COPY tools/embed.sh tools/minify.py tools/pack.c ./tools/
ARG GPSTILES_VERSION=2.3.1-dev
RUN make --no-print-directory GPSTILES_VERSION="${GPSTILES_VERSION}" MODE_FLAGS="-O2" all && \
    strip --strip-all build/gpstiles

FROM debian:bookworm-slim
RUN apt-get update && \
    apt-get install -y --no-install-recommends tini zlib1g && \
    rm -rf /var/lib/apt/lists/* && \
    useradd -r -u 10001 -s /usr/sbin/nologin gpstiles
COPY --from=builder /src/build/gpstiles /usr/local/bin/gpstiles
USER gpstiles
EXPOSE 8080
ENTRYPOINT ["/usr/bin/tini", "--", "/usr/local/bin/gpstiles"]
CMD ["demo", "--host", "0.0.0.0", "--port", "8080"]
