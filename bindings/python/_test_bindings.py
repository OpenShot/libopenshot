# SPDX-License-Identifier: LGPL-3.0-or-later
"""Load the Python bindings and native libraries from this test build."""
import os
import sys

module_dir = os.environ.get('OPENSHOT_TEST_MODULE_DIR')
if module_dir:
    sys.path.insert(0, module_dir)

if os.name == 'nt':
    import ctypes

    # Load dependencies first and keep both directory and library handles
    # alive. MinGW's Python directory can contain older OpenShot DLLs.
    libraries = [
        (os.environ.get('OPENSHOT_TEST_AUDIO_DLL_DIR'), 'libopenshot-audio.dll'),
        (os.environ.get('OPENSHOT_TEST_DLL_DIR'), 'libopenshot.dll'),
    ]
    paths = [directory for directory, _ in libraries if directory]
    paths.extend(os.environ.get('PATH', '').split(os.pathsep))
    os.environ['PATH'] = os.pathsep.join(paths)  # Older MinGW Python
    if hasattr(os, 'add_dll_directory'):
        # Modern Python needs explicit search paths for transitive dependencies.
        _dll_handles = []
        seen = set()
        for directory in paths:
            directory = directory.strip('"')
            if not directory or not os.path.isdir(directory):
                continue
            directory = os.path.abspath(directory)
            key = os.path.normcase(directory)
            if key not in seen:
                _dll_handles.append(os.add_dll_directory(directory))
                seen.add(key)

    _project_dlls = [ctypes.WinDLL(os.path.abspath(os.path.join(directory, name)))
                     for directory, name in libraries if directory]

import openshot
