FROM ubuntu:24.04
ENV DEBIAN_FRONTEND=noninteractive

RUN apt-get update && apt-get install -y --no-install-recommends \
    clang \
    libclang-rt-18-dev \
    cmake \
    ninja-build \
    ca-certificates \
    && rm -rf /var/lib/apt/lists/*

WORKDIR /src
COPY . .

RUN cmake -S . -B build -G Ninja -DCMAKE_CXX_COMPILER=clang++ -DSHM_IPC_ENABLE_ASAN=ON \
    && cmake --build build \
    && cmake -S . -B build-tsan -G Ninja -DCMAKE_CXX_COMPILER=clang++ -DSHM_IPC_ENABLE_ASAN=OFF -DSHM_IPC_ENABLE_TSAN=ON \
    && cmake --build build-tsan

CMD ["sh", "-c", "ctest --test-dir build --output-on-failure && ctest --test-dir build-tsan --output-on-failure"]