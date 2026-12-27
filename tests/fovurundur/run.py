#!/usr/bin/env python3
"""Check FovuRundur at 120 degrees in the two ports' generated rendering fixtures."""
# SPDX-License-Identifier: GPL-2.0-only
import argparse
import importlib.util
import json
from pathlib import Path
import re
import shutil
import sys
import tempfile

from PIL import ImageChops

ROOT = Path(__file__).resolve().parents[2]
sys.dont_write_bytecode = True
spec = importlib.util.spec_from_file_location('rednukem', ROOT / 'tests/rednukem-rendering/run.py')
rednukem = importlib.util.module_from_spec(spec)
spec.loader.exec_module(rednukem)
blood = rednukem.lighting


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('game', choices=('blood', 'duke'))
    parser.add_argument('--assets', type=Path, required=True)
    parser.add_argument('--renderer', choices=('classic', 'opengl', 'vulkan', 'metal'), default='opengl')
    parser.add_argument('--binary', type=Path)
    parser.add_argument('--output', type=Path)
    parser.add_argument('--validation', action='store_true')
    parser.add_argument('--initial-delay-ms', type=int, default=1500)
    parser.add_argument('--timeout', type=int, default=120)
    args = parser.parse_args()
    duke = args.game == 'duke'
    helper = rednukem if duke else blood
    name = 'rednukem' if duke else 'nblood'
    if duke:
        args.grp = next((p for p in args.assets.iterdir() if p.name.lower() == 'duke3d.grp'), None)
        if not args.grp:
            parser.error('Duke requires DUKE3D.GRP in the assets directory')
    else:
        args.map = None
        args.ambient_occlusion = False

    output = args.output.resolve() if args.output else Path(tempfile.mkdtemp(prefix='fovurundur-'))
    if args.output:
        output.mkdir(parents=True)
    print(f'Checking {name} with {args.renderer} in {output}', flush=True)
    binary = output / name
    shutil.copy2(args.binary or ROOT / name, binary)
    helper.generate_fixture(output / 'fixture')
    library = helper.build_input_driver(output)
    renderer = args.renderer
    runtime, command, env = helper.prepare_runtime(
        args, output, binary, library, 'opengl' if renderer == 'classic' else renderer, 0)
    settings = runtime / ('render.cfg' if duke else 'lighting.cfg')
    if renderer == 'classic':
        settings.write_text(settings.read_text().replace('Renderer = 3', 'Renderer = 0')
                            .replace('ScreenBPP = 32', 'ScreenBPP = 8'))
    env['HOME'] = env['XDG_CONFIG_HOME'] = str(runtime)
    with (runtime / 'autoexec.cfg').open('a') as autoexec:
        autoexec.write('fov 120\n')

    scripts = ['fov\nr_fovurundur\nscreenshot\nr_fovurundur 1',
               'screenshot\nr_fovurundur 0', 'screenshot\nr_fovurundur 1\nquit']
    if duke:
        env['REDNUKEM_TEST_READY_LOG'] = str(runtime / 'console.log')
    else:
        env['RENDER_TEST_READY_LOG'] = str(runtime / 'nblood.log')
        scripts.insert(0, 'map VFLIGHT\npause')
    # Rednukem's driver sends Pause before executing its first script.
    env['RENDER_TEST_PRESSES'] = str(len(scripts) + int(duke))
    for index, commands in enumerate(scripts):
        (runtime / f'step-{index}.cfg').write_text(commands + '\n')
    log, errors = blood.run_game(command, runtime, env, runtime / 'console.log', args.timeout, renderer)
    for key, value in (('fov', 120), ('r_fovurundur', 0)):
        if f"'{key}' is '{value}'" not in log:
            errors.append(f'unexpected starting value for {key}')
    mode = dict(classic=0, **rednukem.RENDERERS)[renderer]
    if not re.search(rf'^Renderer\s*=\s*{mode}\s*$', settings.read_text(), re.M):
        errors.append('renderer was not retained')
    saved = runtime / ('render_settings.cfg' if duke else 'lighting_cvars.cfg')
    if not saved.exists() or not re.search(r'^r_fovurundur\s+"?1"?\s*$', saved.read_text(), re.M):
        errors.append('enabled preference was not saved')

    paths = sorted((runtime / 'screenshots').glob('*.png'))
    if len(paths) != 3:
        errors.append(f'expected three captures, got {len(paths)}')
    else:
        off, on, restored = [rednukem.render.inspect_image(path, (800, 600)) for path in paths]
        if ImageChops.difference(off, restored).getbbox():
            errors.append('the original view was not restored exactly')
        change = ImageChops.difference(off, on)
        change.save(output / 'difference.png')
        hud = [(0, 508, 800, 600)] if duke else [(0, 523, 168, 600), (625, 523, 800, 600)]
        if any(change.crop(box).getbbox() for box in hud):
            errors.append('projection affected the opaque HUD')
        for x in (0, 320, 640):
            if not change.crop((x, 280, x + 160, 460)).getbbox():
                errors.append(f'world projection missing near column {x}')

    (output / 'result.json').write_text(json.dumps(dict(errors=errors), indent=2) + '\n')
    print('\n'.join(errors) if errors else 'PASS')
    return int(bool(errors))


if __name__ == '__main__':
    sys.exit(main())
