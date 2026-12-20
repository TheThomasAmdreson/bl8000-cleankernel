"""Extract only the volatile BL8000 ILI7807 boot blocks from the stock Image."""
import hashlib
from pathlib import Path
import sys

image = Path(sys.argv[1]).read_bytes()
if hashlib.sha256(image).hexdigest() != 'd3e99b245c0bf891e009d77b1ff56816b5f0f5f2abb33f5432ab4df801059c35':
    raise SystemExit('Wrong BL8000 stock Image')
base = 0x1e224b8 + 0x100
data = image[base:base+0x14000] + image[base+0x28000:base+0x2a200]
Path(sys.argv[2]).write_bytes(data)
