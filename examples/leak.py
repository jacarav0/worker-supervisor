# uses 10 MB more every half second, like a memory leak
import time
chunks = []
while True:
    chunks.append(b"x" * (10 * 1024 * 1024))
    print(f"using about {len(chunks) * 10} MB", flush=True)
    time.sleep(0.5)
