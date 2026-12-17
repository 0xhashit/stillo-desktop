from pathlib import Path
import tempfile, runpy, os, sys
from unittest.mock import patch
lib=Path("data")
with tempfile.TemporaryDirectory() as td:
    dest=Path(td)
    (dest/"stillo-platform").write_bytes((lib/"platform/stillo-platform").read_bytes())
    (dest/"apt-updates").write_bytes((lib/"updates/apt-updates").read_bytes())
    ns=runpy.run_path(str(dest/"apt-updates"))
    with patch.dict(ns['main'].__globals__, STATE=dest, RUN=dest, POLICY=dest/"policy"):
        ns['refresh']()
        print(ns["PLATFORM"])
        print((dest/'apt-status').read_text().splitlines()[-4:])
        assert ns['PLATFORM']['packages']=='apt'
        for mode in ('off','all','security'):
            (dest/'policy').write_text(ns['policy'](mode,ns["PLATFORM"]['base'],ns["PLATFORM"]['codename']))
            assert ns['config']()==mode
            import subprocess
            subprocess.run(['apt-config','-c',str(dest/'policy'),'dump'],check=True,stdout=subprocess.DEVNULL)
