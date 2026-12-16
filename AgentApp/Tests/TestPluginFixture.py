"""Keep diagnostic roots but retire their private plugin copies."""
import atexit
from pathlib import Path
import tempfile


def temporary_plugins(root: Path) -> Path:
    """Share one fresh directory across all host launches in this test process."""
    root.mkdir(parents=True, exist_ok=True)
    directory = tempfile.TemporaryDirectory(prefix="plugins-", dir=root.absolute())
    # Register before any copies. The bound method keeps the owner alive through
    # restarts and also runs on SystemExit and uncaught Python exceptions.
    atexit.register(directory.cleanup)
    return Path(directory.name)
