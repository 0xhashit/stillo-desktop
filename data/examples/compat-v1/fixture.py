#!/usr/bin/env python3
"""Frozen plugin used as an external v1 consumer in the compatibility test."""
import json
import os
import signal
import sys
from pathlib import Path

state = Path(os.environ["FAGRAN_COMPAT_LOG"])
with state.open("a", encoding="utf-8") as file:
    file.write(json.dumps([os.getpid(), os.environ["FAGRAN_PLUGIN_ID"],
                           os.environ["FAGRAN_PLUGIN_API_VERSION"], sys.argv[1:]]) + "\n")
signal.pause()
