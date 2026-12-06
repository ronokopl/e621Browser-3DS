"""Builds the 3D HOME Menu banner: the official e621 logo + "BROWSER" voxelized in Blender
(tools/blender_banner.py), spinning slowly, converted to CGFX with pycgfx -> cia/banner.cgfx.

  python tools/gen_banner3d.py

Override tool locations with the BLENDER and PYCGFX environment variables.
"""
import json, os, subprocess, sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
BLENDER = os.environ.get('BLENDER', r'E:/SteamLibrary/steamapps/common/Blender/blender.exe')
PYCGFX = os.environ.get('PYCGFX', r'E:/AI/claude/3dsDoom/tools/pycgfx')
WORK = os.path.join(ROOT, 'build', 'banner3d')
OUT = os.path.join(ROOT, 'cia', 'banner.cgfx')

# Size/placement in banner-camera units (camera looks at height 1). The e621 logo is nearly square,
# so it's narrower than a wide wordmark would be.
SCALE = 0.75
CFG = {
    'model': 'logo',
    'image': os.path.join(ROOT, 'assets', 'banner_logo_3d.png'),
    'voxels': 72,          # voxels across the logo
    'depth': 6,            # logo thickness in voxels
    'text_voxels': 120,    # voxels across "BROWSER"
    'logo_width': 17.0 * SCALE,
    'logo_y': 1.0 + 3.0 * SCALE,
    'text_width': 17.0 * SCALE,
    'text_y': 1.0 - 9.5 * SCALE,
    'spin_s': 10,
}


def main():
    os.makedirs(WORK, exist_ok=True)
    glb = os.path.join(WORK, 'logo.glb')
    cfg = dict(CFG, camera_gltf=os.path.join(PYCGFX, 'banner-camera.gltf'), out_glb=glb,
               preview_dir=os.path.join(WORK, 'preview'), preview_angles=[0, 45, 90, 180])
    os.makedirs(cfg['preview_dir'], exist_ok=True)
    cfgpath = os.path.join(WORK, 'logo.json')
    json.dump(cfg, open(cfgpath, 'w'), indent=1)

    r = subprocess.run([BLENDER, '--background', '--factory-startup', '--python',
                        os.path.join(ROOT, 'tools', 'blender_banner.py'), '--', cfgpath],
                       capture_output=True, text=True)
    ok = [l for l in r.stdout.splitlines() if l.startswith('BANNER_OK')]
    if r.returncode or not ok:
        print(r.stdout[-3000:], r.stderr[-2000:])
        raise SystemExit('Blender failed')

    r = subprocess.run([sys.executable, os.path.join(PYCGFX, 'main.py'), glb, OUT],
                       capture_output=True, text=True, cwd=PYCGFX)
    if r.returncode or not os.path.exists(OUT):
        print(r.stdout, r.stderr)
        raise SystemExit('pycgfx failed')
    size = os.path.getsize(OUT)
    print(OUT, '%d KiB' % (size // 1024), ok[0].split(' previews=')[0])
    if size > 512 * 1024:
        raise SystemExit('banner CGFX over the 512 KiB HOME Menu limit: lower voxels or depth')


if __name__ == '__main__':
    main()
