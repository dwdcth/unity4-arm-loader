"""Create a separate X35S game_core.apk with Unity mobile multithreaded rendering."""
import argparse
import hashlib
import os
from pathlib import Path
import shutil
import tempfile
import zipfile


MAIN = "assets/bin/Data/mainData"
ORIGINAL = "0b3cd8694083952f7c0b0b759554ff8cb5cb5524a1165079190f08289149b6c1"


def build(source: Path, destination: Path) -> None:
    if source.resolve() == destination.resolve() or destination.exists():
        raise FileExistsError("Choose a new output file so the original APK is preserved")
    with zipfile.ZipFile(source) as apk:
        settings = bytearray(apk.read(MAIN))
        if hashlib.sha256(settings).hexdigest() != ORIGINAL:
            raise ValueError("Unexpected mainData. Verify PlayerSettings for this game build")
        # Unity 4.7.2f1 PlayerSettings.m_MobileMTRendering, object offset 837984 + 105.
        settings[838089] = 1
        entries = len(apk.infolist())
    with tempfile.TemporaryDirectory(dir=destination.parent) as tmp:
        output = Path(tmp) / "game_core.apk"
        shutil.copyfile(source, output)
        # Keep the compressed resources byte-for-byte, replacing the directory entry
        # for mainData. Unity reads the central directory when mounting the APK.
        with zipfile.ZipFile(output, "a", allowZip64=False) as apk:
            apk.filelist.remove(apk.NameToInfo.pop(MAIN))
            apk.writestr(MAIN, settings, compress_type=zipfile.ZIP_DEFLATED)
        with zipfile.ZipFile(output) as apk:
            if len(apk.infolist()) != entries or apk.read(MAIN) != settings:
                raise ValueError("APK verification failed")
        os.replace(output, destination)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("source", type=Path)
    parser.add_argument("destination", type=Path)
    args = parser.parse_args()
    build(args.source, args.destination)
