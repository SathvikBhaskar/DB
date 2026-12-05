FROM debian:bookworm-slim AS build
RUN apt-get update && apt-get install -y --no-install-recommends \
      cmake g++ make libfmt-dev libspdlog-dev \
    && rm -rf /var/lib/apt/lists/*
WORKDIR /src
COPY CMakeLists.txt ./
COPY cli/ cli/
COPY storage/ storage/
COPY wal/ wal/
RUN cmake -S . -B /out -DBUILD_TESTING=OFF -DCMAKE_BUILD_TYPE=Release \
    && cmake --build /out --parallel 2 --target ignis ignis-inspect

FROM debian:bookworm-slim
RUN apt-get update && apt-get install -y --no-install-recommends python3 libfmt9 libspdlog1.10 \
    && rm -rf /var/lib/apt/lists/*
WORKDIR /app
COPY --from=build /out/ignis /usr/local/bin/ignis
COPY --from=build /out/ignis-inspect /usr/local/bin/ignis-inspect
COPY playground/server.py ./
COPY playground/static/ static/
ENV HOST=0.0.0.0 PORT=8080 IGNIS_BINARY=/usr/local/bin/ignis PYTHONUNBUFFERED=1
USER 65532:65532
EXPOSE 8080
CMD ["python3", "server.py"]
