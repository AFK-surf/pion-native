FROM ubuntu:24.04 AS build
RUN apt-get update && apt-get install -y --no-install-recommends \
        ca-certificates curl gcc git libc6-dev \
    && rm -rf /var/lib/apt/lists/*

# Pion's compiler, one build of its main branch, pinned by commit and checksum.
ARG PION_REV=e1a7720a4ad6053d246a454209a903cff0bc6c83
ARG PION_SHA256=00bd68fd1fc7e07d63f6fb19ee66d7fd3307b50443539d67034416f1368ac05c
RUN curl -fsSL -o /tmp/pion.tar.gz \
        "https://github.com/AFK-surf/pion/releases/download/ci-toolchains-e/pion-${PION_REV}-linux-x86_64.tar.gz" \
    && echo "${PION_SHA256}  /tmp/pion.tar.gz" | sha256sum -c - \
    && mkdir /opt/pion && tar -xzf /tmp/pion.tar.gz --strip-components=1 -C /opt/pion && rm /tmp/pion.tar.gz

WORKDIR /app
# aio and http1 come from their own repositories, at the commits in pion.toml and pion.lock.
COPY pion.toml pion.lock ./
COPY src ./src
RUN /opt/pion/bin/pionc build --release --locked -o server .

FROM ubuntu:24.04
COPY --from=build /app/server /server
EXPOSE 8080
CMD ["/server"]
