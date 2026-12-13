#!/usr/bin/env python3
"""Write packages.json for the website's package explorer from the packages a repository database lists.

Usage: index.py REPO-DIR DB-FILE OUTPUT
Only for display: pacman trusts the signed database, never this file.

Public at https://stillo.org/repo/packages.json (CORS open, no-cache). The format is stable: "schema" is 1, and
fields are only ever added. A change that removes or renames a field raises "schema".
Top level: schema, repository, server, generated (Unix time), packages[].
Each package: name, version, description, arch, url, license[], depends[], optdepends[] ("name: why"),
provides[], replaces[], conflicts[], installed_size and download_size (bytes), build_date (Unix time),
filename (relative to https://stillo.org/repo/stillo/os/x86_64/; add .sig for its signature), files[].
"""
import json, os, subprocess, sys, tarfile, time

repo_dir, db_file, output = sys.argv[1:4]
multi = {'depend', 'optdepend', 'makedepend', 'provides', 'conflict', 'replaces', 'license', 'group', 'backup'}

def pkginfo(path):
    text = subprocess.run(['bsdtar', '-xOf', path, '.PKGINFO'], capture_output=True, text=True, check=True).stdout
    info = {}
    for line in text.splitlines():
        if ' = ' not in line or line.startswith('#'):
            continue
        key, value = line.split(' = ', 1)
        if key in multi:
            info.setdefault(key, []).append(value)
        else:
            info[key] = value
    return info

# The database names the current file of each package (older files may still sit next to them).
files = []
with tarfile.open(db_file) as db:
    for member in db.getmembers():
        if member.name.endswith('/desc'):
            desc = db.extractfile(member).read().decode()
            lines = desc.splitlines()
            files.append(lines[lines.index('%FILENAME%') + 1])

packages = []
for name in sorted(files):
    path = os.path.join(repo_dir, name)
    info = pkginfo(path)
    listing = subprocess.run(['bsdtar', '-tf', path], capture_output=True, text=True, check=True).stdout.split()
    pkgfiles = sorted(f for f in listing if not f.startswith('.') and not f.endswith('/'))
    packages.append({
        'name': info['pkgname'], 'version': info['pkgver'], 'description': info.get('pkgdesc', ''),
        'arch': info.get('arch', ''), 'url': info.get('url', ''), 'license': info.get('license', []),
        'depends': info.get('depend', []),
        'optdepends': info.get('optdepend', []), 'provides': info.get('provides', []),
        'replaces': info.get('replaces', []), 'conflicts': info.get('conflict', []),
        'installed_size': int(info.get('size', 0)), 'download_size': os.path.getsize(path),
        'build_date': int(info.get('builddate', 0)), 'filename': name, 'files': pkgfiles,
    })
with open(output, 'w') as out:
    json.dump({'schema': 1, 'repository': 'stillo', 'server': 'https://stillo.org/repo/$repo/os/$arch',
               'generated': int(time.time()), 'packages': packages}, out, indent=1, ensure_ascii=False)
print(f'{output}: {len(packages)} packages')
