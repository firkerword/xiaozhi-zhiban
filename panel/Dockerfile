FROM python:3.12-alpine

WORKDIR /app
COPY . /app

ENV PYTHONUNBUFFERED=1
EXPOSE 3000

CMD ["python", "-u", "/app/addon_entry.py"]
