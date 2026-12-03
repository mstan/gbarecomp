"""Existing interpreter-rejection fixture, only registered in a qa-stop build."""
import os
import subprocess
import sys

env = dict(os.environ, SDL_AUDIODRIVER="dummy")
for mode in ("--force", "--bridge"):
    result = subprocess.run([sys.argv[1], mode], env=env, capture_output=True, text=True)
    assert result.returncode not in (0, 2, 7), (mode, result.returncode, result.stderr)
    assert "STRICT_STATIC" in result.stderr and "interpreter execution" in result.stderr, (mode, result.stderr)
print("qa-stop build rejects forced and explicit interpreter execution")
