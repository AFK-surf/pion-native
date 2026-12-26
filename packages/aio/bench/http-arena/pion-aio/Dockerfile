FROM ubuntu:24.04 AS build
RUN apt-get update && apt-get install -y --no-install-recommends \
        ca-certificates curl gcc git libc6-dev \
    && rm -rf /var/lib/apt/lists/*

# Pion's compiler, one build of its main branch, pinned by commit and checksum.
ARG PION_REV=1a85c58f0e4467963332ba776cddb6c969f8e3f6
ARG PION_SHA256=1d57b6793a7ae743541e4def480205812295de26641a12f1f47cd442ba558564
RUN curl -fsSL -o /tmp/pion.tar.gz \
        "https://github.com/AFK-surf/pion/releases/download/ci-toolchains-1/pion-${PION_REV}-linux-x86_64.tar.gz" \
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
