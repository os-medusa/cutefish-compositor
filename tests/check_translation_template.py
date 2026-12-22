# SPDX-License-Identifier: BSD-3-Clause
"""Check the gettext template against strings currently shipped by the project."""
from pathlib import Path
import subprocess
import sys
import tempfile

xgettext, msgcmp, root, *sources = sys.argv[1:]
root = Path(root)
files = []
desktop_files = []
for source in sources:
    path = root / source
    if path.is_dir():
        files.extend(str(file.relative_to(root)) for file in path.rglob("*")
                     if file.suffix in (".h", ".cpp"))
    elif path.suffix == ".desktop":
        desktop_files.append(source)
    else:
        files.append(source)

template = root / "po/cutefish-compositor.pot"
with tempfile.TemporaryDirectory() as directory:
    extracted = Path(directory) / "current.pot"
    subprocess.run([xgettext, "--from-code=UTF-8", "--keyword=tr", "--keyword=trc:1c,2",
                    "--keyword=trn:1,2", "--keyword=trNoop", "--keyword=dtr:2",
                    "--keyword=dtrc:2c,3", "--keyword=dtrn:2,3", "-o", extracted,
                    *sorted(set(files)), *desktop_files], cwd=root, check=True)
    # Compare message identities in both directions; ignore comments, source
    # locations and gettext's generation timestamp.
    try:
        for catalog, reference in [(template, extracted), (extracted, template)]:
            subprocess.run([msgcmp, "--use-untranslated", "--no-fuzzy-matching",
                            catalog, reference], check=True)
    except subprocess.CalledProcessError:
        sys.exit("Translation template is stale; run the update-translations target.")
