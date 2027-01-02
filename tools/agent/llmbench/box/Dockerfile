# The sandbox of the LLM benchmark (tools/agent/llmbench): no phone tools, no network except the model server.
FROM ubuntu:26.04
RUN apt-get update && apt-get install -y --no-install-recommends python3 python3-pytest git ripgrep gcc g++ libc6-dev make \
    libbsd0 libuuid1 libzstd1 zlib1g ca-certificates socat procps less file jq patch time && rm -rf /var/lib/apt/lists/*
COPY tripwire bench-build /usr/local/bin/
RUN chmod 755 /usr/local/bin/tripwire /usr/local/bin/bench-build && \
    for t in pa27 pa ctx27 fastboot adb usbipd ssh scp; do ln -s tripwire /usr/local/bin/$t; done && \
    (userdel -r ubuntu || true) && useradd -m -u 1000 bench && mkdir -p /work /bench-log && chown bench /work /bench-log
USER bench
ENV PATH=/home/bench/redfin27-build/toolchain/llvm/bin:/usr/local/bin:/usr/bin:/bin \
    LD_LIBRARY_PATH=/home/bench/redfin27-build/toolchain/CommandLineTools/usr/libdispatch/lib \
    PYTHONDONTWRITEBYTECODE=1
WORKDIR /work
