FROM python:3.12-alpine

WORKDIR /app

# MQTT 桥接依赖（仅当 MQTT_HOST 配置后才会启用）
RUN pip install --no-cache-dir paho-mqtt==2.1.0

COPY xclock_hub.py /app/xclock_hub.py
COPY static /app/static

EXPOSE 8091

ENV HUB_PORT=8091 \
    XCLOCK_URL=http://192.168.1.143:8090 \
    POLL_SEC=3 \
    TZ=Asia/Shanghai

CMD ["python", "-u", "/app/xclock_hub.py"]
