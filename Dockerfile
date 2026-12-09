FROM ubuntu:24.04 AS build
RUN apt-get update && apt-get install -y --no-install-recommends make clang-18 llvm-18-dev libzstd-dev zlib1g-dev
WORKDIR /src
COPY . .
RUN make -j"$(nproc)" CXX=clang++-18 LLVM_CONFIG=llvm-config-18 build/ddb

FROM ubuntu:24.04
RUN apt-get update && apt-get install -y --no-install-recommends libllvm18 && useradd -u 10001 -m ddb && mkdir /data && chown ddb /data
COPY --from=build /src/build/ddb /usr/local/bin/ddb
USER ddb
EXPOSE 7000
CMD ["ddb", "--data", "/data", "--host", "0.0.0.0", "--listen", "7000"]
