FROM ubuntu:24.04 AS build
RUN apt-get update && apt-get install -y --no-install-recommends \
        ca-certificates curl gcc git libc6-dev \
    && rm -rf /var/lib/apt/lists/*

# Build the entry and the local copies of aio in compare.sh with the same Pion release.
ARG PION_VERSION=0.2.1
ARG PION_SHA256=4c7ac66a3f075c3913788415f5e174b1e9f16a7bd55936b93c60575045f12e16
RUN curl -fsSL -o /tmp/pion.tar.gz \
        "https://github.com/AFK-surf/pion/releases/download/v${PION_VERSION}/pion-${PION_VERSION}-linux-x86_64.tar.gz" \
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
