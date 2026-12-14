# /// script
# requires-python = ">=3.11,<3.15"
# dependencies = ["UnityPy==1.25.4", "etcpak==0.9.15"]
# ///
"""Convert one static, non-mipmapped Unity 4 Texture2D into a separate asset."""
import argparse
from pathlib import Path
from zlib import crc32

import UnityPy
from UnityPy.enums import TextureFormat


def convert(source: Path, destination: Path, target: TextureFormat, raw: bool = False) -> None:
    env = UnityPy.load(str(source))
    objects = list(env.objects)
    if len(objects) != 1 or objects[0].type.name != "Texture2D":
        raise ValueError(f"{source} must contain a single Texture2D")
    tex = objects[0].read()
    if tex.m_IsReadable or tex.m_MipMap or tex.m_ImageCount != 1:
        raise ValueError("This converter requires a non-readable 2D texture with one mip level")
    if tex.m_TextureFormat not in (TextureFormat.RGBA4444, TextureFormat.RGBA32,
                                    TextureFormat.ARGB32, TextureFormat.RGB24):
        raise ValueError(f"Unsupported source format {tex.m_TextureFormat}")
    image = tex.image.convert("RGBA")
    if target == TextureFormat.ETC_RGB4 and image.getchannel("A").getextrema() != (255, 255):
        raise ValueError("ETC1 requires opaque pixels")
    before = len(tex.image_data)
    original_crc = crc32(tex.image_data)
    tex.set_image(image, target)
    tex.save()
    result = env.file.save()
    check = next(iter(UnityPy.load(result).objects)).read()
    blocks = ((image.width + 3) // 4) * ((image.height + 3) // 4)
    expected = blocks * (8 if target == TextureFormat.ETC_RGB4 else 16)
    if (check.m_TextureFormat != target or len(check.image_data) != expected
            or check.m_CompleteImageSize != expected or check.image.size != image.size):
        raise ValueError("Converted asset failed texture format, size or dimensions check")
    with destination.open("xb") as output:
        output.write(check.image_data if raw else result)
    print(f"{tex.m_Name} {image.width}x{image.height} {target.name} {before} -> {expected} bytes")
    if raw:
        print(f"CRC32 {original_crc:08x} -> {crc32(check.image_data):08x}")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("source", type=Path)
    parser.add_argument("destination", type=Path)
    formats = {"astc": TextureFormat.ASTC_RGBA_4x4, "etc2": TextureFormat.ETC2_RGBA8,
               "etc1": TextureFormat.ETC_RGB4}
    parser.add_argument("--format", choices=formats, default="astc")
    parser.add_argument("--raw", action="store_true", help="Write GPU blocks without a Unity or ASTC header")
    args = parser.parse_args()
    convert(args.source, args.destination, formats[args.format], args.raw)
