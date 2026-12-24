"""Make the Kokiri boots' wheel icon from the game's own files, for link > equips' boots wheel.

The game has no Kokiri boots item or icon (no boots worn is the Kokiri boots). The wheel shows the
boots' empty box as the item Item_Melody_StormSong (no song has an icon), so this renders one of
Link's boots from his model (Player_Adult: Boots_Ankle_A, Boots_Metal_A, Boots_Far_A/B, with the
Mt_Boots_Player_Adult albedo and AO) side-on, as the iron and hover boots' icons are, and writes
it, and its blurred shadow, as that item's icon (ASTC 4x4, as the game's: astc.py), which gz's
equipment picker shows for the Kokiri boots:

    <out>/romfs/UI/Tex/Icon/Item_Melody_StormSong.bntx.zs
    <out>/romfs/UI/Tex/IconSh/Item_Melody_StormSong_Sh.bntx.zs

    python kokiri_boots.py <mod folder> [--png preview.png]

e.g. Lichii's load/0400486024DEC000/sloperinaGZ. Made from your dump, so it isn't part of the
release. Set OOTMENU_NUP to the dump's path (see ../nupfs.py). Needs zstandard, numpy, Pillow and
texture2ddecoder.
"""
import argparse
import os
import sys

import zstandard

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
sys.path.insert(0, os.path.dirname(HERE))
import bntx  # noqa: E402
import gamefiles  # noqa: E402
import mesh  # noqa: E402
import render  # noqa: E402

ITEM = 'Item_Melody_StormSong'
SHAPES = ['Boots_Ankle_A_low__Mt_Boots', 'Boots_Metal_A_low__Mt_Boots_Metal', 'Boots_Far_B_low__Mt_Boots_Far',
          'Boots_Far_A_low__Mt_Boots_Far_AlphaMask']
# the camera that matches the iron boots' icon when their model is rendered so: turned a little
# towards the toe, looking slightly down
YAW, PITCH = 0.4, 0.12


def main():
    ap = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    ap.add_argument('out', help='the mod folder (romfs/ is made in it)')
    ap.add_argument('--png', help='also save the icon as this PNG')
    args = ap.parse_args()

    model = mesh.load(gamefiles.read('romfs/Model/Player_Adult.Player_Adult.bfres.zs'))
    alb = render.load_tex(gamefiles.read('romfs/Tex/Mt_Boots_Player_Adult_Alb.bntx.zs'))
    ao = render.load_tex(gamefiles.read('romfs/Tex/Mt_Boots_Player_Adult_AO.bntx.zs'))
    icon = render.render([(model[n], alb, ao, None) for n in SHAPES], size=341, ss=4, yaw=YAW, pitch=PITCH)
    shadow = render.shadow(icon)
    if args.png:
        icon.save(args.png)

    for folder, image, name, template in (
            ('Icon', icon, ITEM, 'romfs/UI/Tex/Icon/Armor_Adult_HeavyBoot.bntx.zs'),
            ('IconSh', shadow, ITEM + '_Sh', 'romfs/UI/Tex/IconSh/Armor_Adult_HeavyBoot_Sh.bntx.zs')):
        # the template's texture name is as long as ours (Armor_Adult_HeavyBoot / Item_Melody_StormSong)
        data = bntx.write(gamefiles.read(template), image, name)
        path = os.path.join(args.out, 'romfs', 'UI', 'Tex', folder, name + '.bntx.zs')
        os.makedirs(os.path.dirname(path), exist_ok=True)
        with open(path, 'wb') as f:
            # as the game's icons: one frame, no dictionary (gz's icon reader takes no other)
            f.write(zstandard.ZstdCompressor(level=19).compress(data))
        print(path)


if __name__ == '__main__':
    main()
