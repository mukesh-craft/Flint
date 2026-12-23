# Cill Linux verification image: official Swift image (multi-arch)
# + GTK4/WebKitGTK dev libraries + Rustup (for flint_std).
# Build: docker build -t cill-linux-base -f cill/platform/linux/Dockerfile .
FROM swift:6.0-jammy
RUN apt-get update && apt-get install -y gcc pkg-config xvfb curl libgtk-4-dev libsqlite3-dev libcurl4-openssl-dev && (apt-get install -y libwebkitgtk-6.0-dev || apt-get install -y libwebkit2gtk-4.1-dev) && rm -rf /var/lib/apt/lists/*
RUN curl -fsSL https://sh.rustup.rs | sh -s -- -y --profile minimal
ENV PATH=/root/.cargo/bin:$PATH
WORKDIR /work
