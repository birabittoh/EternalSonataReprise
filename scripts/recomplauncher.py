"""Stage the manifest with the platform-specific parts."""
import json
from pathlib import Path


def stage_manifest(destination, is_windows, is_macos=False):
    source = Path(__file__).resolve().parent.parent / "recomplauncher.json"
    # Settings and saves are in {data} on every system (--user_data_root).
    manifest = json.loads(source.read_text(encoding="utf-8"))
    if is_macos:
        # The SDK keeps a bundle's logs in Application Support.
        manifest["folders"]["logs"] = [
            {"path": "{home}/Library/Application Support/eternalsonata/logs"}]
    if is_windows:
        manifest["settings"].append({
            "id": "graphics_api", "label": "Graphics API",
            "choices": [
                {"label": "Automatic", "set": {"gpu_backend": '"any"'}},
                {"label": "Direct3D 12", "set": {"gpu_backend": '"d3d12"'}},
                {"label": "Vulkan", "set": {"gpu_backend": '"vulkan"'}},
            ],
            "defaults": {"gpu_backend": '"any"'},
        })
    else:
        manifest["looks"] = {"graphics": "vulkan"}
    Path(destination, "recomplauncher.json").write_text(
        json.dumps(manifest, indent=2) + "\n", encoding="utf-8")
