"""Checks of the solidified Extensions class, run on the host through the Berry Python port."""

from __future__ import annotations

import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

from newmota.model import ROOT

BERRY_ROOT = ROOT / "src/third_party/berry"
SOURCE = ROOT / "src/app/services/berry/modules/newmota/embedded/extension_class.be"

# The firmware's path module, log() and the newmota driver functions, replaced by host
# stand-ins. A temporary directory stands for /; the main files, which the firmware reads from
# the packages, the stand-ins and this runner live beside it.
RUNNER = """
import global
import sys
sys.path().push(_argv[3])
var drivers = []
var newmota = module("newmota")
newmota.add_driver = def (d) drivers.push(d) end
newmota.remove_driver = def (d)
  var i = drivers.find(d)
  if i != nil drivers.remove(i) end
end
newmota.gc = def () return 0 end
global.newmota = newmota
global.log = def (m, l) print("log", l, m) end
compile(open(_argv[1]).read())()
var extensions = global.Extensions()
def start(id)
  try
    extensions.start(id, _argv[2] + id + ".be", "C_" + id)
    print(id, "started", drivers[-1] == extensions._ext[id])
  except .. as error, message
    print(id, error, message)
  end
end
def stop(id)
  try
    if !extensions.stop(id)
      print(id, "not running")
      return
    end
    print(id, "stopped", drivers.size(), extensions._ext.contains(id), global.contains("C_" + id))
  except .. as error, message
    print(id, error, message)
  end
end
for id : ["good", "good", "noclass", "unl", "bad", "alias"]
  start(id)
end
print(extensions.list())
print(extensions.running("good"), extensions.running("noclass"), extensions.running("missing"))
for id : ["unl", "bad", "bad", "missing", "alias"]
  stop(id)
end
print("Inner", global.contains("Inner"))
start("unl")
print(extensions.list())
"""

# Newmota creates the class without arguments.
EXTENSION = """class C_{id}
  def init(extra) assert(extra == nil) end
end
"""

# The manifest's class is a global that names a class of another name.
ALIAS = """class Inner
end
C_alias = Inner
"""

UNLOAD = """class C_{id}
  def unload() {body} end
end
"""


class ExtensionClassTest(unittest.TestCase):
    def test_start_stop_list(self):
        with tempfile.TemporaryDirectory() as name:
            helpers = Path(name)
            directory = helpers / "main"
            directory.mkdir()
            root = helpers / "root"
            root.mkdir()
            (helpers / "path.be").write_text(
                f"import os\nvar path = module('path')\nvar root = '{root}'\n"
                "path.isdir = def (p) return os.path.isdir(root + p) end\n"
                # Sorted, as LittleFS lists a directory.
                "path.listdir = def (p)\n"
                "  var r = []\n"
                "  for n : os.listdir(root + p)\n"
                "    var i = 0\n"
                "    while i < size(r) && r[i] < n i += 1 end\n"
                "    r.insert(i, n)\n"
                "  end\n"
                "  return r\n"
                "end\n"
                "return path\n"
            )
            (directory / "good.be").write_text(EXTENSION.format(id="good"))
            (directory / "noclass.be").write_text("")
            (directory / "alias.be").write_text(ALIAS)
            (directory / "unl.be").write_text(UNLOAD.format(id="unl", body='print("unload unl")'))
            (directory / "bad.be").write_text(
                UNLOAD.format(id="bad", body='raise "io_error", "port busy"')
            )
            for extension in ("alias", "bad", "good", "noclass", "unl"):
                (root / f"{extension}.next").write_text("")
            for other in ("off.next_", ".next", "autoexec.be", "old.be_", "_persist.json"):
                (root / other).write_text("")
            (root / "dir.next").mkdir()
            (helpers / "runner.be").write_text(RUNNER)
            result = subprocess.run(
                [
                    sys.executable,
                    "-m",
                    "berry_port",
                    "-s",
                    "-g",
                    str(helpers / "runner.be"),
                    str(SOURCE),
                    str(directory) + "/",
                    str(helpers),
                ],
                cwd=BERRY_ROOT,
                capture_output=True,
                text=True,
                check=True,
            )
        lines = result.stdout.splitlines()
        self.assertEqual(
            lines,
            [
                "good started true",
                "good value_error already started",
                "noclass value_error class C_noclass not found",
                "unl started true",
                "bad started true",
                "alias started true",
                '{"Running":["alias","bad","good","unl"],"Stopped":["noclass"],"Disabled":["off"]}',
                "true false false",
                # unload() runs after the driver is removed; the class global is undefined.
                "log 2 EXT: stopping unl",
                "unload unl",
                "unl stopped 3 false false",
                # An error in unload() is logged and the stop completes.
                "log 2 EXT: stopping bad",
                "log 1 EXT: bad: unload failed [io_error] port busy",
                "bad stopped 2 false false",
                "bad not running",
                "missing not running",
                # The manifest's global is undefined, not the global of the class's own name.
                "log 2 EXT: stopping alias",
                "alias stopped 1 false false",
                "Inner true",
                "unl started true",
                '{"Running":["good","unl"],"Stopped":["alias","bad","noclass"],"Disabled":["off"]}',
            ],
        )


if __name__ == "__main__":
    unittest.main()
