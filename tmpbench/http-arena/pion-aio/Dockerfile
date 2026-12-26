FROM ubuntu:24.04 AS build
RUN apt-get update && apt-get install -y --no-install-recommends \
        ca-certificates curl gcc git libc6-dev \
    && rm -rf /var/lib/apt/lists/*

# Pion's compiler, one build of its main branch, pinned by commit and checksum.
ARG PION_REV=b0c6c09c006da5fcb7d11fd93f533542337ca038
ARG PION_SHA256=a52c7c6f837974c71af2c58c68ddacc86de9c5b19bc29ce1ce842c8fccc25d51
RUN curl -fsSL -o /tmp/pion.tar.gz \
        "https://github.com/AFK-surf/pion/releases/download/ci-toolchains-b/pion-${PION_REV}-linux-x86_64.tar.gz" \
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
