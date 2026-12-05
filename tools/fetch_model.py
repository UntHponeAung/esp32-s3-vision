"""Install the exact ESP32-S3 object model used by this firmware."""
import hashlib
import os
import shutil
import sys
import tempfile
from pathlib import Path
from urllib.request import urlopen
from zipfile import BadZipFile, ZipFile


# Pin the archive and the S3 weights together. The component contains models for several chips.
PACKAGE = (
    "https://components-file.espressif.com/components/espressif/coco_detect/"
    "0.4.3/espressif__coco_detect-v0.4.3.zip"
)
MEMBER = "models/s3/coco_detect_yolo11n_320_s8_v1.espdl"
MODEL = Path(__file__).resolve().parents[1] / "models" / "coco320.espdl"
SIZE = 2_858_512
DIGEST = "69a2125826430a46dca7edeb9193324da12758be7bcfa34d862ce31f34152986"


def verified(data):
    """Check the byte count and SHA-256 of the extracted weights."""
    return len(data) == SIZE and hashlib.sha256(data).hexdigest() == DIGEST


def install():
    """Reuse a verified local copy or install one from the component archive."""
    if MODEL.exists():
        if MODEL.stat().st_size == SIZE and verified(MODEL.read_bytes()):
            print("Object model already verified.")
            return
        raise ValueError(f"Unexpected contents at {MODEL}. Move the file aside and rerun.")

    # Keep partial downloads out of the build. The final rename stays on the same filesystem.
    with tempfile.TemporaryDirectory(dir=MODEL.parent) as temporary:
        archive_path = Path(temporary) / "component.zip"
        with urlopen(PACKAGE, timeout=60) as response, archive_path.open("wb") as archive:
            shutil.copyfileobj(response, archive)
        # Only the S3 model is linked into this firmware.
        with ZipFile(archive_path) as package:
            if package.getinfo(MEMBER).file_size != SIZE:
                raise ValueError("The upstream model has an unexpected size.")
            model_bytes = package.read(MEMBER)
        if not verified(model_bytes):
            raise ValueError("The upstream model failed SHA-256 verification.")
        candidate = Path(temporary) / "verified.espdl"
        candidate.write_bytes(model_bytes)
        os.replace(candidate, MODEL)
    print(f"Verified and installed {MODEL.name}.")


# Give the builder one actionable error if the download or verification fails.
if __name__ == "__main__":
    try:
        install()
    except (OSError, BadZipFile, KeyError, ValueError) as error:
        sys.exit(f"Model setup failed: {error}")
