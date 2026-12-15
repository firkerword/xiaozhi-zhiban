FROM python:3.12-alpine

WORKDIR /app
COPY . /app
RUN pip install --no-cache-dir paho-mqtt==2.1.0

ENV PYTHONUNBUFFERED=1
EXPOSE 8091

CMD ["python", "-u", "/app/combined_entry.py"]
