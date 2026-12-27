# syntax=docker/dockerfile:1

FROM debian:bookworm-slim AS builder

ARG CRAWL_VERSION=0.35-mp0

RUN apt-get update && apt-get install -y --no-install-recommends \
    build-essential \
    pkg-config \
    bison \
    flex \
    libncursesw5-dev \
    liblua5.4-dev \
    libsqlite3-dev \
    libpng-dev \
    zlib1g-dev \
    python3 \
    python3-yaml \
    python-is-python3 \
    perl \
    && rm -rf /var/lib/apt/lists/*

WORKDIR /src
COPY crawl-ref /src/crawl-ref

WORKDIR /src/crawl-ref/source
RUN printf '%s\n' "${CRAWL_VERSION}" > util/release_ver \
    && printf '%s\n' "${CRAWL_VERSION}" > .ver \
    && printf '%s\n' "${CRAWL_VERSION}" > webserver/webtiles/version.txt \
    && make -j"$(nproc)" WEBTILES=y SRC_VERSION="${CRAWL_VERSION}"

FROM debian:bookworm-slim AS runtime

ENV LANG=C.UTF-8 LC_ALL=C.UTF-8

RUN apt-get update && apt-get install -y --no-install-recommends \
    libncursesw6 \
    liblua5.4-0 \
    libsqlite3-0 \
    libpng16-16 \
    zlib1g \
    python3 \
    python3-venv \
    python3-yaml \
    ca-certificates \
    && rm -rf /var/lib/apt/lists/*

WORKDIR /app/crawl-ref/source

COPY --from=builder /src/crawl-ref/source/crawl ./crawl
COPY --from=builder /src/crawl-ref/source/dat ./dat
COPY --from=builder /src/crawl-ref/source/util/webtiles-init-player.sh ./util/webtiles-init-player.sh
COPY --from=builder /src/crawl-ref/source/webserver ./webserver
COPY --from=builder /src/crawl-ref/settings ../settings
COPY --from=builder /src/crawl-ref/docs ../docs

RUN chmod +x ./crawl ./util/webtiles-init-player.sh \
    && python3 -m venv ./webserver/venv \
    && ./webserver/venv/bin/pip install --no-cache-dir -r ./webserver/requirements/base.py3.txt \
    && ln -s /data/saves ./saves \
    && ln -s /data/rcs ./rcs \
    && printf 'password_db: /data/db/passwd.db3\nsettings_db: /data/db/user_settings.db3\ncrypt_algorithm: "6"\ncrypt_salt_length: 16\n' > ./webserver/config.yml

RUN printf '#!/bin/sh\nset -e\nmkdir -p /data/saves /data/rcs/running /data/rcs/ttyrecs /data/db\nexec /app/crawl-ref/source/webserver/venv/bin/python /app/crawl-ref/source/webserver/server.py --no-daemon --no-pidfile --logfile - "$@"\n' > /usr/local/bin/docker-entrypoint.sh \
    && chmod +x /usr/local/bin/docker-entrypoint.sh

VOLUME ["/data"]
EXPOSE 8080
STOPSIGNAL SIGTERM

ENTRYPOINT ["/usr/local/bin/docker-entrypoint.sh"]
