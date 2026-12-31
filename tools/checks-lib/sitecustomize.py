# SPDX-License-Identifier: GPL-3.0-or-later
"""For tools/run-checks: notes which files of the tree a Python check opens ($EG_CHECKS_TRACE)."""
import os
import sys

if os.environ.get('EG_CHECKS_TRACE'):
    def _watch():
        base, trace, seen = os.environ['EG_CHECKS_BASE'], os.environ['EG_CHECKS_TRACE'], set()
        tree = base + '/work/tree/'

        def hook(event, args):
            if event != 'open' or not isinstance(args[0], str) or args[0] == trace:
                return
            # The copy's Eglantine/ is also reached as the build cache's "source".
            path = os.path.normpath(os.path.join(os.getcwd(), args[0])).replace(base + '/cache/source/', tree + 'Eglantine/', 1)
            if path.startswith(tree) and path not in seen:
                seen.add(path)
                with open(trace, 'a') as out:
                    out.write(path[len(tree):] + '\n')
        sys.addaudithook(hook)
    _watch()
