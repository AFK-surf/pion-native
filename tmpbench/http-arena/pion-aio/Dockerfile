FROM ubuntu:24.04 AS build
RUN apt-get update && apt-get install -y --no-install-recommends \
        ca-certificates curl gcc git libc6-dev \
    && rm -rf /var/lib/apt/lists/*

# Pion's compiler, one build of its main branch, pinned by commit and checksum.
ARG PION_REV=cdb67f0a341e189b20d0e55d9bb7cae9140f30ed
ARG PION_SHA256=3f8474761f40df031f88d182cdbf3c877a73644ef5add49f222447f693e91382
RUN curl -fsSL -o /tmp/pion.tar.gz \
        "https://github.com/AFK-surf/pion/releases/download/ci-toolchains-c/pion-${PION_REV}-linux-x86_64.tar.gz" \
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
