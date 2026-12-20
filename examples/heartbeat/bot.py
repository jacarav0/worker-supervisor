import os, time, datetime
name = os.environ.get("BOT_NAME", "bot")
while True:
    print(f"{datetime.datetime.now():%H:%M:%S} {name} working in {os.getcwd()}", flush=True)
    time.sleep(3)
