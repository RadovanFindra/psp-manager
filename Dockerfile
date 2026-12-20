FROM python:3.12-slim AS build
RUN apt-get update && apt-get install -y --no-install-recommends g++ \
    && rm -rf /var/lib/apt/lists/*
RUN pip wheel --no-cache-dir -w /wheels requests future aenum cryptography pycryptodomex ecdsa fastxor

FROM python:3.12-slim
WORKDIR /app
RUN --mount=type=bind,from=build,source=/wheels,target=/wheels \
    pip install --no-cache-dir --no-index --find-links /wheels requests future aenum cryptography pycryptodomex ecdsa fastxor
COPY common.py installer.py savestore.py umdstore.py unpack.py webserver.py psp.ico ./
COPY important_files ./important_files
ENV PSP_DATA_DIR=/data PYTHONUNBUFFERED=1
VOLUME /data
EXPOSE 8080
CMD ["python", "webserver.py", "--host", "0.0.0.0", "--port", "8080"]
