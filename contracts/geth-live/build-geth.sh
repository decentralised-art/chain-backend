#!/bin/sh
# Build the pinned Geth release in a disposable tree. The module cache is read-only.
set -eu
cd "$(dirname "$0")"
target=${1:-"$PWD/geth-dcn"}
case "$target" in /*) ;; *) echo 'please give an absolute output path' >&2; exit 1 ;; esac
python3 - "$target" <<'PY'
import json,shutil,subprocess,sys,tempfile
from pathlib import Path
src=json.loads(subprocess.check_output(['go','mod','download','-json','github.com/ethereum/go-ethereum@v1.17.11']))
if src['Sum']!='h1:Q0sVOeGVnOBOSvSWXYfS8TnAIGrh9eyHfHpwIXf+rNw=':raise RuntimeError('unexpected Geth module')
with tempfile.TemporaryDirectory(prefix='dcn-geth-build-') as tmp:
 tree=Path(tmp)/'geth'
 shutil.copytree(src['Dir'],tree)
 tracers=tree/'eth/tracers/live'
 main=tree/'cmd/geth'
 for d in (tracers,main):d.chmod(0o755)
 (tracers/'dcn').mkdir()
 shutil.copyfile('tracer/tracer.go',tracers/'dcn/tracer.go')
 (main/'dcn_import.go').write_text('package main\nimport _ "github.com/ethereum/go-ethereum/eth/tracers/live/dcn"\n')
 subprocess.run(['go','build','-mod=readonly','-trimpath','-o',sys.argv[1],'./cmd/geth'],cwd=tree,check=True)
PY
