"""Run the Python presence client for the equivalence test. Test-only."""
import sys
import time
from pathlib import Path

sys.path.insert(0, str(Path(sys.argv[1]) / 'scripts'))
import discord_presence

presence = discord_presence.Presence(client_id='123', pid=42)
time.sleep(0.4)
presence.close()
