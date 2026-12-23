"""Run local/reference/foul-play against the private local server.

Foul Play fetches a login assertion from the public server; a --no-security
server needs none, so that request is skipped and nothing logs in anywhere.
Started by run_ab.py (B = foul-play) with local/reference/fp-venv's Python.
"""
import asyncio
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "local" / "reference" / "foul-play"))


async def login(self):
    await self.get_id_and_challstr()
    await self.send_message("", [f"/trn {self.username},0,"])
    await asyncio.sleep(3)
    return self.username


if __name__ == "__main__":
    from fp.main import run_foul_play
    from fp.websocket_client import PSWebsocketClient

    PSWebsocketClient.login = login
    asyncio.run(run_foul_play())
