#!/usr/bin/env python3
"""latency_proxy.py LISTEN_PORT TARGET_PORT ONE_WAY_MS : TCP proxy adding a one-way delay to every chunk, plus a
connection-setup cost (2 x one-way, like a TCP handshake) before the first request of each new connection."""
import asyncio, sys, time
LP, TP, D = int(sys.argv[1]), int(sys.argv[2]), float(sys.argv[3]) / 1000.0
async def pump(reader, writer, first_extra):
    q = asyncio.Queue(); extra = first_extra
    async def sender():
        while True:
            due, data = await q.get()
            if data is None: break
            await asyncio.sleep(max(0, due - time.monotonic()))
            writer.write(data); await writer.drain()
        writer.close()
    task = asyncio.create_task(sender())
    while True:
        data = await reader.read(65536)
        if not data: await q.put((0, None)); break
        await q.put((time.monotonic() + D + extra, data)); extra = 0
    await task
async def handle(cr, cw):
    sr, sw = await asyncio.open_connection("127.0.0.1", TP)
    await asyncio.gather(pump(cr, sw, 2 * D), pump(sr, cw, 0), return_exceptions=True)
async def main():
    srv = await asyncio.start_server(handle, "127.0.0.1", LP)
    print("ready", flush=True)
    async with srv: await srv.serve_forever()
asyncio.run(main())
