FROM debian:trixie-slim@sha256:8aa5a7bf5a1955bddbe7d74fcdd0b91ab30e74362a8b73af672b0481b35b44a0

LABEL ai.ephemeral=true

# Pin the Debian build as well as LLVM's version for repeatable formatting.
ENV HOGAN_CLANG_FORMAT_VERSION=19.1.7
RUN apt-get update \
 && apt-get install -y --no-install-recommends \
      clang-format-19=1:19.1.7-3+b1 libclang-cpp19=1:19.1.7-3+b1 python3 \
 && rm -rf /var/lib/apt/lists/*

WORKDIR /src
ENTRYPOINT ["python3"]
