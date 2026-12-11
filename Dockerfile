FROM ubuntu:24.04 AS build
RUN apt-get update && apt-get install -y --no-install-recommends \
    ca-certificates clang cmake ninja-build git curl zip unzip tar pkg-config \
    build-essential autoconf automake libtool python3 && rm -rf /var/lib/apt/lists/*
WORKDIR /project
COPY . .
RUN bash tools/bootstrap.sh && cmake --preset release && cmake --build --preset release \
    && strip build/release/rbc_server build/release/rbc_admin

FROM ubuntu:24.04
RUN apt-get update && apt-get install -y --no-install-recommends ca-certificates libstdc++6 \
    && rm -rf /var/lib/apt/lists/* \
    && useradd --uid 10001 --create-home cache
COPY --from=build /project/build/release/rbc_server /usr/local/bin/rbc_server
COPY --from=build /project/build/release/rbc_admin /usr/local/bin/rbc_admin
USER 10001:10001
ENTRYPOINT ["/usr/local/bin/rbc_server"]
