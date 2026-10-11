"""Latency probe: measure the whole glass-to-glass chain with OBS as the medium.

The package never imports or modifies the shipped application.  It publishes a
pattern that encodes the instant it was drawn, reads that pattern back from a
capture source, and reports the difference.
"""

from .protocol import PROTOCOL_VERSION

__all__ = ["PROTOCOL_VERSION"]
