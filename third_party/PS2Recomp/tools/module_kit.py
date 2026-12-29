#!/usr/bin/env python3
"""Writes what ps2xPrepare needs to compile a game on the player's machine, and what the runner needs to load the result.

usage: module_kit.py <kit dir> <generated dir> --sources <PS2Recomp> --config <toml> --entries <file> --imports <file>
                     [--profile <profdata>] -- <compiler> <flags to preprocess with>

Kit: base.h (every header in one file), module.cpp, imports.s, game.toml, vu1_entries.txt, kit.profdata.
Generated, for the runner: module_key.h, module_imports.inc.
The key changes with anything that changes the compiled game or how it talks to the runner.
"""
import glob, hashlib, os, re, shutil, subprocess, sys


def main():
    cut = sys.argv.index('--')
    kit, generated, command = sys.argv[1], sys.argv[2], sys.argv[cut + 1:]
    options = dict(zip(sys.argv[3:cut:2], sys.argv[4:cut:2]))
    here = os.path.join(options['--sources'], 'ps2xPrepare')
    os.makedirs(kit, exist_ok=True)
    os.makedirs(generated, exist_ok=True)

    text = subprocess.run(command + ['-E', '-dD', '-P', os.path.join(here, 'kit', 'base_all.h')], check=True, stdout=subprocess.PIPE).stdout.decode()
    # The compiler defines its own.
    own = subprocess.run(command + ['-E', '-dM', '-x', 'c++', os.devnull], check=True, stdout=subprocess.PIPE).stdout.decode()
    # Those of the command line are not in it, and the compiler of the kit is not told about them.
    given = {re.split(r'[=]', f[2:])[0] for f in command if f.startswith('-D')}
    builtin = {line.split()[1].split('(')[0] for line in own.splitlines()} - given
    seen, lines = set(), []
    for line in text.splitlines():
        m = re.match(r'#define (\w+)', line)
        if m and m.group(1) in builtin and m.group(1) not in seen:
            seen.add(m.group(1))  # only its first definition is the compiler's
            continue
        lines.append(line)
    base = '#pragma once\n' + '\n'.join(lines) + '\n'

    imports = [l for l in open(options['--imports']).read().split() if l]
    digest = hashlib.sha256(base.encode())
    for name in sorted(glob.glob(os.path.join(options['--sources'], 'ps2xRecomp', '**', '*.[ch]*'), recursive=True)
                       + glob.glob(os.path.join(here, '**', '*.[ch]*'), recursive=True)):
        digest.update(open(name, 'rb').read())
    for option in ('--config', '--entries', '--imports', '--profile'):
        if option in options:
            digest.update(open(options[option], 'rb').read())
    key = digest.hexdigest()[:12]

    def put(folder, name, content):
        path = os.path.join(folder, name)
        if not os.path.exists(path) or open(path).read() != content:
            open(path, 'w', newline='\n').write(content)

    put(kit, 'base.h', base)
    put(kit, 'module.cpp', '#define PS2X_MODULE_KEY "%s"\n#define PS2X_IMPORT_COUNT %d\n' % (key, len(imports)) + open(os.path.join(here, 'kit', 'module.cpp')).read())
    stubs = '.bss\n.balign 16\n.globl ps2x_import\nps2x_import: .skip %d\n.text\n' % (8 * len(imports))
    stubs += ''.join('.globl %s\n%s: jmpq *ps2x_import+%d(%%rip)\n' % (s, s, 8 * i) for i, s in enumerate(imports))
    put(kit, 'imports.s', stubs)
    shutil.copy(options['--config'], os.path.join(kit, 'game.toml'))
    shutil.copy(options['--entries'], os.path.join(kit, 'vu1_entries.txt'))
    shutil.copy(options['--profile'], os.path.join(kit, 'kit.profdata'))
    put(generated, 'module_key.h', '#pragma once\n#define PS2X_MODULE_KEY "%s"\n' % key)
    put(generated, 'module_imports.inc', ''.join('".quad %s\\n"\n' % s for s in imports))
    print('module key', key, len(imports), 'imports', len(base) >> 10, 'KiB of headers')


main()
