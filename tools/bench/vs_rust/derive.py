"""Generate benchmark codecs in a scratch directory, not in the source tree."""
import re
import shutil
import subprocess
import sys
from pathlib import Path

source = Path(sys.argv[1])
dest = Path(sys.argv[2]) / source.stem
dest.mkdir(parents=True, exist_ok=True)
model = Path(shutil.copy(source, dest))
subprocess.run([sys.executable, 'tools/derive/derive.py', model], check=True)

# tools/derive currently omits explicit moves of owned fields. Only adjust
# compiler-identified transfers in the generated file, never the input model.
output = model.with_name(model.stem + '_derived.bhop')
# Box.new consumes the nested status, but the checker doesn't yet flag this
# particular missing move. Without it, retweets retain freed URL lists.
output.write_text(re.sub(r'Box\[Status\]\.new\((f_t\d+)\)', r'Box[Status].new(move \1)', output.read_text()))
for attempt in range(5):
    check = subprocess.run(['build/bhopc', 'check', dest], capture_output=True, text=True)
    if check.returncode == 0:
        break
    sites = re.findall(re.escape(str(output)) + r':(\d+):(\d+): error\[missing-move-marker\]', check.stderr)
    if not sites or attempt == 4:
        sys.exit(check.stderr)
    lines = output.read_text().splitlines(keepends=True)
    for row, col in sorted(((int(r)-1, int(c)-1) for r, c in sites), reverse=True):
        line = lines[row]
        lines[row] = line[:col] + 'move ' + line[col:]
    output.write_text(''.join(lines))
