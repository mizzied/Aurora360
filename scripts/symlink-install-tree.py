#!/usr/bin/env python3

from pathlib import PurePath
import errno
import json
import os
import shlex
import shutil
import subprocess
import sys

def destdir_join(d1: str, d2: str) -> str:
    if not d1:
        return d2
    # c:\destdir + c:\prefix must produce c:\destdir\prefix
    return str(PurePath(d1, *PurePath(d2).parts[1:]))

def no_symlink_privilege(e: BaseException) -> bool:
    # Windows without Developer Mode or Administrator: ERROR_PRIVILEGE_NOT_HELD
    return os.name == 'nt' and getattr(e, 'winerror', None) == 1314

copy_fallback = False
introspect = os.environ.get('MESONINTROSPECT')
out = subprocess.run([*shlex.split(introspect), '--installed'],
                     stdout=subprocess.PIPE, check=True).stdout
for source, dest in json.loads(out).items():
    bundle_dest = destdir_join('qemu-bundle', dest)
    path = os.path.dirname(bundle_dest)
    try:
        os.makedirs(path, exist_ok=True)
    except BaseException as e:
        print(f'error making directory {path}', file=sys.stderr)
        raise e
    try:
        if copy_fallback:
            raise PermissionError(1314)
        os.symlink(source, bundle_dest)
    except BaseException as e:
        if isinstance(e, OSError) and e.errno == errno.EEXIST:
            continue
        if copy_fallback or no_symlink_privilege(e):
            # Copy what exists now (firmware, keymaps); build outputs don't
            # yet and are run from the build directory anyway.
            if not copy_fallback:
                print('symlink-install-tree: no symlink privilege, copying '
                      'data files into qemu-bundle instead (enable Developer '
                      'Mode for links)', file=sys.stderr)
                copy_fallback = True
            if os.path.isfile(source):
                shutil.copy2(source, bundle_dest)
            elif os.path.isdir(source):
                shutil.copytree(source, bundle_dest, dirs_exist_ok=True)
            continue
        if os.name == 'nt':
            print('Please enable Developer Mode to support soft link '
                  'without Administrator permission')
        print(f'error making symbolic link {dest}', file=sys.stderr)
        raise e
