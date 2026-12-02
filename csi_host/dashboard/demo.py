"""Demo mode: room state comes from a remote control instead of the sensing.

Everything about the mesh stays real: which nodes report, their RSSI and
frame counts, joins, leaves and coordinator changes. Only the sensing result
of each live link (state, presence and motion ratios) is replaced, so the
mesh renegotiation can be shown while sensing is still being tuned.
"""

import random
import threading

STATES = ("EMPTY", "STILL", "MOVING")
# Typical presence / motion ratios (feature divided by its threshold) per state.
LEVELS = {"EMPTY": (0.45, 0.30), "STILL": (1.7, 0.55), "MOVING": (2.4, 1.9)}
SMOOTH = 0.35


class Demo:
    def __init__(self):
        self._lock = threading.Lock()
        self.state = None  # None = live sensing
        self._ratios = {}
        self.room = "UNKNOWN"
        self.live_links = 0

    def set(self, state):
        if state not in STATES and state is not None:
            raise ValueError(f"state must be one of {', '.join(STATES)} or live")
        with self._lock:
            self.state = state

    def info(self):
        return {"state": self.state or "LIVE", "room": self.room, "links": self.live_links}

    def _ratio(self, key, state):
        pr0, mr0 = LEVELS[state]
        pr_t, mr_t = pr0 * random.uniform(0.85, 1.15), mr0 * random.uniform(0.85, 1.15)
        pr, mr = self._ratios.get(key, (pr_t, mr_t))
        pr += (pr_t - pr) * SMOOTH
        mr += (mr_t - mr) * SMOOTH
        self._ratios[key] = (pr, mr)
        return round(pr, 2), round(mr, 2)

    def apply(self, m):
        """Rewrites one gateway 'state' event in place of the sensing result."""
        nodes = m.get("nodes") or []
        with self._lock:
            state = self.state
            if state is None:
                out = m
            else:
                mocked = []
                for n in nodes:
                    pr, mr = self._ratio(n.get("rx"), state)
                    mocked.append({**n, "state": state, "pr": pr, "mr": mr, "cal": 1, "mu": 1})
                out = {**m, "nodes": mocked, "state": state if mocked else m.get("state", "UNKNOWN")}
            self.room = out.get("state", "UNKNOWN")
            self.live_links = len(nodes)
        return out
