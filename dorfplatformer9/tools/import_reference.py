"""Import runtime data from the supplied Dorfplatformer9 reference bundle."""
import argparse
import base64
import hashlib
import json
from pathlib import Path
import re
import shutil
import subprocess
import unicodedata
import xml.etree.ElementTree as ET


# These SVGs produce identical SDL_image pixels after the indicated flip.
# Bind matches to the verified file content so edited artwork is imported independently.
SVG_EQUIVALENTS = {
    "451589123a4ca655d18ea6be9ac727aa75860b6d39acddf6b29e62c44f4324ee": ("tile-13", 0),
    "797391cf5cfa40625ee5797b34946738816cf399da2c573fd1b19428aee98b68": ("tile-13", 1),
    "813f3f504d10aa6bd440560866214d391b71ac83942dcc839af4354b189acdb1": ("tile-10", 0),
    "ef5038ff1a0bfc7f44f4bffdbfdef5e99dc567d05c59890b04d5a370beb0d40d": ("tile-10", 0),
    "eb492dc237b7cf17acd5f69562e3c05bf9f2839740d12c3820d6cfbf60c34a07": ("tile-10", 0),
    "584c8c694c1a303042fa78b0b80111dd4f08c0ab6e6a37a7f6ba263696920d43": ("tile-20", 0),
    "f73ff680c1ddc9dd8a71a326e5bff55d3470055ea783cae408fc73a539247261": ("tile-20", 1),
    "57060251bd2730d4210896bd64acd095cce362eb29d7019b7fdbcdfea5841f98": ("tile-22", 0),
    "c714ced23fdc81218eed8b4ccd937d1ccff2321cbc9032921584bc700599d179": ("tile-22", 1),
}


def filename_part(name):
    normalized = unicodedata.normalize("NFKD", name).encode("ascii", "ignore").decode()
    return re.sub(r"[^a-z0-9]+", "-", normalized.lower()).strip("-") or "unnamed"


def import_reference(samples, output):
    ffmpeg = shutil.which("ffmpeg")
    if not ffmpeg:
        raise RuntimeError("Install FFmpeg with libvorbis support and add it to PATH")
    project = json.loads((samples / "source/project.json").read_text(encoding="utf-8"))
    targets = {target["name"]: (index, target)
               for index, target in enumerate(project["targets"], 1)}
    levels, = (values for name, values in targets["Stage"][1]["lists"].values() if name == "Levels")
    if len(levels) != 6 or any(not code.startswith(f"[code]|1-{index}|")
                               for index, code in enumerate(levels, 1)):
        raise ValueError("Expected the six original Dorfplatformer9 level codes")

    # Read the object and theme sections to select assets; package the codes verbatim.
    object_markers = {1, 15, 17, 19, 24, 25}
    tiles = set()
    themes = set()
    for code in levels:
        _, _, objects, metadata = code.split(">")
        tiles.update(map(int, objects.split("|")))
        theme, upper_theme, end = metadata.split("|")
        if end != "[/code]":
            raise ValueError("Missing level code terminator")
        themes.update((int(theme), int(upper_theme)))
    tiles = sorted(tiles - object_markers)
    costumes = {
        "tile": ("Levels", tiles),
        "sky": ("Stage", sorted(themes | {1, 7})),
        "boss_sky": ("Stage", (7,)),
        "player": ("Player body", (1, 2, 3, 4, 5, 7, 8, 9, 10)),
        "player_face": ("Player out", range(2, 12)),
        "enemy": ("Enemy", (2, 3, 6, 7, 8, 9, 10)),
        "guard": ("Boss", (1,)),
        "dragon": ("Dragon", (1, 4)),
        "fireball": ("Ball", (1,)),
        "touch_button": ("Phone Controls", range(1, 6)),
        "hud_day": ("Figur7", (1, 2, 3, 5)),
        "hud_digit": ("Figur9", range(1, 12)),
        "flag": ("fane", (1,)),
        "flag_icon": ("fane", (1,)),
        "menu": ("Menu", (1,)),
        "world_flood": ("Figur3", (1,)),
        "world_warning": ("Figur4", (1,)),
        "game_over": ("Dynamick", (2,)),
        "ending": ("Intro/BadEnding", (1, 2)),
        "transition": ("Died/Pipie", range(1, 7)),
    }
    sounds = {
        "day": ("Teme Day", sorted(themes | {4, 7})),
        "day_change": ("Figur8", (1, 2)),
        "power_sound": ("Power up", (1, 2)),
        "night": ("Teme N", sorted(themes | {6})),
        "player_sound": ("Player", range(2, 5)),
        "pipe_sound": ("Died/Pipie", (2,)),
        "goal_sound": ("Fane+", (4,)),
        "fireball_sound": ("Ball", (1,)),
        "dragon_sound": ("Dragon", (1, 2)),
        "death_sound": ("Died/Pipie", (1, 3)),
        "game_over_sound": ("Dynamick", (3,)),
    }
    output.mkdir(parents=True, exist_ok=True)

    manifest = output / "media.txt"
    old_files = set()
    if manifest.is_file():
        for line in manifest.read_text(encoding="utf-8").splitlines():
            fields = line.split()
            if len(fields) >= 4 and fields[0] in {"image", "sound"}:
                filename = fields[3]
                if re.fullmatch(r"[a-z0-9-]+\.(png|svg|wav|ogg)", filename):
                    old_files.add(filename)

    new_files = set()
    canonical_files = {}
    pending_manifest = output / "media.txt.tmp"
    with pending_manifest.open("w", encoding="utf-8") as media:
        for kind, collection, source_folder, groups in (
            ("image", "costumes", "images", costumes),
            ("sound", "sounds", "audio", sounds),
        ):
            for group, (target_name, indices) in groups.items():
                target_index, target = targets[target_name]
                for index in indices:
                    asset = target[collection][index - 1]
                    original = asset["md5ext"]
                    if Path(original).name != original:
                        raise ValueError(f"Invalid asset filename {original}")
                    source = samples / "assets" / source_folder / original
                    if group == "hud_digit" or (group == "hud_day" and index <= 3):
                        source = Path(__file__).resolve().parents[1] / "art" / "hud" / original
                    suffix = ".ogg" if kind == "sound" else source.suffix
                    if kind == "image":
                        pivot_x, pivot_y, resolution = (asset[key] for key in
                                                       ("rotationCenterX", "rotationCenterY",
                                                        "bitmapResolution"))
                    embedded_png = None
                    if group in {"flag_icon", "sky", "menu"} or (group, index) in {("player", 7), ("player_face", 9)}:
                        # SDL_image's SVG decoder cannot draw embedded raster images.
                        svg = ET.parse(source).getroot()
                        image = svg.find(".//{http://www.w3.org/2000/svg}image")
                        href = image.attrib["{http://www.w3.org/1999/xlink}href"]
                        prefix, payload = href.split(",", 1)
                        if prefix != "data:image/png;base64":
                            raise ValueError(f"Expected an embedded PNG in {original}")
                        embedded_png = base64.b64decode(payload, validate=True)
                        if group == "flag_icon":
                            translation = re.fullmatch(r"translate\(([^,]+),([^\)]+)\)", svg[0].attrib["transform"])
                            scaling = re.fullmatch(r"scale\(([^,]+),([^\)]+)\)", image.attrib["transform"])
                            offset_x, offset_y = map(float, translation.groups())
                            scale_x, scale_y = map(float, scaling.groups())
                            if scale_x != scale_y or scale_x <= 0:
                                raise ValueError(f"Unsupported exit icon scale in {original}")
                            pivot_x -= offset_x + float(image.attrib["x"]) * scale_x
                            pivot_y -= offset_y + float(image.attrib["y"]) * scale_y
                            resolution = 1 / scale_x
                        elif group in {"sky", "menu"}:
                            resolution = 2
                        else:
                            resolution = float(image.attrib["width"]) / float(svg.attrib["width"])
                        pivot_x *= resolution
                        pivot_y *= resolution
                        suffix = ".png"
                    filename = (f"{target_index:02}-{filename_part(target_name)}-"
                                f"{kind}-{index:03}-{filename_part(asset['name'])}{suffix}")
                    content = source.read_bytes() if embedded_png is None else embedded_png
                    digest = hashlib.sha256(content).hexdigest()
                    identity, orientation = SVG_EQUIVALENTS.get(digest, (digest, 0))
                    canonical, canonical_orientation = canonical_files.setdefault(
                        (kind, identity), (filename, orientation)
                    )
                    if canonical == filename and filename not in new_files:
                        destination = output / filename
                        if kind == "sound":
                            pending_audio = destination.with_suffix(".ogg.tmp")
                            try:
                                subprocess.run([
                                    ffmpeg, "-nostdin", "-hide_banner", "-loglevel", "error", "-y",
                                    "-i", str(source), "-map", "0:a:0", "-map_metadata", "-1",
                                    "-c:a", "libvorbis", "-q:a", "5", "-f", "ogg", str(pending_audio),
                                ], check=True)
                                pending_audio.replace(destination)
                            finally:
                                pending_audio.unlink(missing_ok=True)
                        else:
                            destination.write_bytes(content)
                        new_files.add(filename)
                    fields = [kind, group, index, canonical]
                    if kind == "image":
                        fields.extend((pivot_x, pivot_y, resolution, orientation ^ canonical_orientation))
                    print(*fields, file=media)

        ui_art = Path(__file__).resolve().parents[1] / "art" / "ui"
        shutil.copyfile(ui_art / "Main.ttf", output / "main.ttf")
        shutil.copyfile(ui_art / "OFL.txt", output / "main-ofl.txt")
        print("font ui 1 main.ttf", file=media)
        print("license ui 1 main-ofl.txt", file=media)
        shutil.copyfile(ui_art / "FREETYPE-LICENSE.txt", output / "freetype-license.txt")
        print("license ui 2 freetype-license.txt", file=media)

    pending_manifest.replace(manifest)
    for filename in old_files - new_files:
        (output / filename).unlink(missing_ok=True)

    (output / "levels.txt").write_bytes(("\n".join(levels) + "\n").encode("utf-8"))
    (output / "ready").touch()


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("samples", type=Path)
    parser.add_argument("output", type=Path)
    arguments = parser.parse_args()
    import_reference(arguments.samples, arguments.output)
