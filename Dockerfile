FROM python:3.13-slim

ENV PYTHONDONTWRITEBYTECODE=1 \
    PYTHONUNBUFFERED=1

WORKDIR /app

COPY server/requirements.txt ./requirements.txt
RUN pip install --no-cache-dir -r requirements.txt

COPY server ./server
RUN apt-get update && \
    apt-get install -y --no-install-recommends gcc libc6-dev && \
    gcc -O3 -shared -fPIC server/dither_sierra_sorbet.c server/dither_calibrated.c -o server/_dither.so -lm && \
    apt-get purge -y --auto-remove gcc libc6-dev && \
    rm -rf /var/lib/apt/lists/*

USER 10001:10001
EXPOSE 8000

CMD ["uvicorn", "server.app:app", "--host", "0.0.0.0", "--port", "8000"]