"""Compatibility name for plugins written when the desktop was called Fagran: `import fagran` keeps working
and gives the same module as `import stillo`."""
import sys

import stillo

sys.modules[__name__] = stillo
