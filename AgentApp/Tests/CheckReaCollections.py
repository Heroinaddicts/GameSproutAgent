"""Use a fresh desktop and native projection cache for retained collection checks."""
from pathlib import Path
import tempfile

from CheckRea import check
from DesktopFixture import arguments


if __name__ == "__main__":
    args = arguments()
    with tempfile.TemporaryDirectory(dir=args.scratch.resolve(), prefix="rea-collections-") as folder:
        check(args, Path(folder), "collections")
