"""Python wrapper for the Kaze toolchain (see kaze_lang.cli)."""

__version__ = "1.0.0"
__all__ = ["__version__", "find_kaze", "run_kaze"]

from .cli import find_kaze, run_kaze  # noqa: E402
