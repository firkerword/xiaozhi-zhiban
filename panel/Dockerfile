FROM python:3.12-alpine

WORKDIR /app
COPY . /app

ENV PYTHONUNBUFFERED=1
EXPOSE 8091

CMD ["python", "-u", "/app/combined_entry.py"]
