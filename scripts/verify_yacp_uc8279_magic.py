"""Record Pro-driver command streams on Linux/macOS or Windows/WSL.

Prerequisites: Python 3, Git, and the freeink-sdk submodule from the revision
pinned in .yacp-source.json (initialize it with git submodule update --init
freeink-sdk if missing). Linux/macOS need a C++17 compiler named c++ on PATH.
Windows retains the Ubuntu WSL workflow, with c++ installed in that distribution.
No firmware build is needed: the normal YACP SDK patches are applied to a private
copy under OUTPUT/sdk-source, never to the developer's SDK. Existing OUTPUT
directories are refused, and all qualification sources, logs and results remain.
"""
import argparse
import json
import os
from pathlib import Path
import shlex
import shutil
import subprocess

from patch_yacp_sdk import apply_patches

ROOT = Path(__file__).resolve().parents[1]


def windows_host():
    return os.name == 'nt'


def unix(path):
    path = path.resolve()
    if not windows_host():
        return path.as_posix()
    if len(path.drive) != 2 or path.drive[1] != ':':
        raise ValueError('Windows/WSL qualification needs drive-mounted source and output paths, not UNC paths')
    return '/mnt/' + path.drive[0].lower() + path.as_posix()[2:]


def host_command(command):
    if windows_host():
        return ['wsl', '-d', 'Ubuntu', '--', 'bash', '-lc', shlex.join(command)]
    return command


def prerequisites():
    sdk = ROOT / 'freeink-sdk'
    required = (
        sdk / 'libs/display/FreeInkDisplay/src',
        sdk / 'libs/display/FreeInkDisplay/include',
        sdk / 'libs/display/FreeInkDisplay/test/host/pro_stubs',
        sdk / 'libs/display/FreeInkDisplay/test/host/test_pro.cpp',
    )
    if any(not path.exists() for path in required):
        raise ValueError('Missing freeink-sdk qualification sources. Initialize the pinned submodule with '
                         'git submodule update --init freeink-sdk; this script does not change it.')
    policy = json.loads((ROOT / '.yacp-source.json').read_text(encoding='utf-8'))
    for name in policy['sdk_patches']:
        if not (ROOT / 'scripts/sdk_patches' / name).is_file():
            raise ValueError('Missing reviewed SDK patch: ' + name)
    for tool in ('git', 'wsl' if windows_host() else 'c++'):
        if not shutil.which(tool):
            raise ValueError('Missing qualification prerequisite on PATH: ' + tool)
    return policy


def prepare_sdk(output, policy):
    prepared = output / 'sdk-source'
    sdk = prepared / 'freeink-sdk'
    shutil.copytree(ROOT / 'freeink-sdk', sdk,
                    ignore=shutil.ignore_patterns('.git', '.pio', '__pycache__'))
    patches = prepared / 'scripts/sdk_patches'
    patches.mkdir(parents=True)
    (prepared / '.yacp-source.json').write_text(json.dumps(policy), encoding='utf-8')
    for name in policy['sdk_patches']:
        shutil.copy2(ROOT / 'scripts/sdk_patches' / name, patches / name)
    # A separate repository prevents git apply from resolving the parent checkout.
    subprocess.run(['git', '-C', str(sdk), 'init', '--quiet'], check=True,
                   stdout=subprocess.DEVNULL, stderr=subprocess.PIPE)
    apply_patches(prepared)
    return sdk / 'libs/display/FreeInkDisplay'


def run(output):
    policy = prerequisites()
    output = output.resolve()
    source_sdk = (ROOT / 'freeink-sdk').resolve()
    if output == source_sdk or source_sdk in output.parents:
        raise ValueError('Qualification output must be outside the developer SDK')
    unix(ROOT)
    unix(output)
    output.mkdir(parents=True, exist_ok=False)
    sdk = prepare_sdk(output, policy)
    host = sdk / 'test/host'
    # Copy the module, not a header allowlist that can lag behind its pinned SDK.
    for folder in ('src', 'include'):
        shutil.copytree(sdk / folder, output / folder)
    shutil.copytree(host / 'pro_stubs', output, dirs_exist_ok=True)
    # Extend the local host fixture with the real SDK's Classic enum for exclusion tests.
    board_stub = output / 'BoardConfig.h'
    board_stub.write_text(board_stub.read_text(encoding='utf-8').replace(
        'XteinkX4Pro, Sticky', 'XteinkX4Pro, XteinkX4Classic, Sticky'), encoding='utf-8')
    shutil.copy2(host / 'pro_stubs/EpdBus.h', output / 'src/bus/EpdBus.h')
    programs = [('existing', host / 'test_pro.cpp'),
                ('magic', ROOT / 'test/yacp_refresh/test_uc8279_magic.cpp')]
    for single in (False, True):
        for name, source in programs:
            executable = output / (name + ('-single' if single else '-dual'))
            args = ['c++', '-std=c++17', '-Wall', '-Wextra', '-Wno-unused-parameter', '-Wno-unused-function',
                    '-DBOARD_HAS_PSRAM=1', '-DARDUINO=1', '-I' + unix(output), '-I' + unix(output / 'include')]
            if single:
                args.append('-DEINK_DISPLAY_SINGLE_BUFFER_MODE=1')
            args += [unix(source), unix(output / 'src/FreeInkDisplay.cpp')]
            args += [unix(output / f'src/driver/{driver}Driver.cpp') for driver in ('Ssd1677', 'Uc8179', 'Uc8279X4')]
            commands = [args + ['-o', unix(executable)], [unix(executable)]]
            if name == 'existing':
                commands.append([unix(executable), 'sticky'])
            with (output / (executable.name + '.log')).open('x', encoding='utf-8') as log:
                for command in commands:
                    subprocess.run(host_command(command),
                                   stdout=log, stderr=subprocess.STDOUT, check=True)
            print(executable.name + ': passed', flush=True)
    (output / 'result.json').write_text(json.dumps({'passed': True, 'physical_waveform_validated': False}), encoding='utf-8')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('output', type=Path)
    try:
        run(parser.parse_args().output)
    except (ValueError, FileNotFoundError) as error:
        parser.exit(2, f'{error}\n')
