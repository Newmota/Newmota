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
# stand-ins. The test class keeps the extensions in a temporary directory instead of /ext/; the
# stand-ins and this runner live beside it.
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
var Base = global.Extensions
class Test : Base
  static dir = _argv[2]
end
var extensions = Test()
def start(id)
  try
    extensions.start(id, extensions.dir + id + ".be", "C_" + id)
    print(id, "started", extensions._ext[id].settings, drivers[-1] == extensions._ext[id])
  except .. as error, message
    print(id, error, message)
  end
end
def stop(id)
  try
    extensions.stop(id)
    print(id, "stopped", drivers.size(), extensions._ext.contains(id), global.contains("C_" + id))
  except .. as error, message
    print(id, error, message)
  end
end
for id : ["good", "good", "bare", "broken", "list", "noclass", "unl", "bad", "alias"]
  start(id)
end
print(extensions.list())
print(extensions.running("good"), extensions.running("broken"), extensions.running("missing"))
for id : ["unl", "bad", "bad", "missing", "alias"]
  stop(id)
end
print("Inner", global.contains("Inner"))
start("unl")
print(extensions.list())
"""

EXTENSION = """class C_{id}
  var settings
  def init(settings) self.settings = settings end
end
"""

# The manifest's class is a global that names a class of another name.
ALIAS = """class Inner
  var settings
  def init(settings) self.settings = settings end
end
C_alias = Inner
"""

UNLOAD = """class C_{id}
  var settings
  def init(settings) self.settings = settings end
  def unload() {body} end
end
"""


class ExtensionClassTest(unittest.TestCase):
    def test_start_stop_list(self):
        with tempfile.TemporaryDirectory() as name:
            helpers = Path(name)
            directory = helpers / "ext"
            directory.mkdir()
            (helpers / "path.be").write_text(
                "import os\nvar path = module('path')\n"
                "path.exists = def (p) return os.path.exists(p) end\n"
                "path.isdir = def (p) return os.path.isdir(p) end\n"
                # Sorted, as LittleFS lists a directory.
                "path.listdir = def (p)\n"
                "  var r = []\n"
                "  for n : os.listdir(p)\n"
                "    var i = 0\n"
                "    while i < size(r) && r[i] < n i += 1 end\n"
                "    r.insert(i, n)\n"
                "  end\n"
                "  return r\n"
                "end\n"
                "return path\n"
            )
            for extension in ("good", "bare", "broken", "list"):
                (directory / f"{extension}.be").write_text(EXTENSION.format(id=extension))
            (directory / "noclass.be").write_text("")
            (directory / "alias.be").write_text(ALIAS)
            (directory / "unl.be").write_text(UNLOAD.format(id="unl", body='print("unload unl")'))
            (directory / "bad.be").write_text(
                UNLOAD.format(id="bad", body='raise "io_error", "port busy"')
            )
            (directory / "off.be_").write_text(EXTENSION.format(id="off"))
            (directory / "pack.next_").write_text("")
            (directory / "dir.be").mkdir()
            (directory / "good.json").write_text('{"interval":5}')
            (directory / "broken.json").write_text('{"interval":')
            (directory / "list.json").write_text("[5]")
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
        lines = result.stdout.replace(str(directory) + "/", "").splitlines()
        self.assertEqual(
            lines,
            [
                "good started {'interval': 5} true",
                "good value_error already started",
                "bare started {} true",
                "broken value_error broken.json is not a JSON object",
                "list value_error list.json is not a JSON object",
                "noclass value_error class C_noclass not found",
                "unl started {} true",
                "bad started {} true",
                "alias started {} true",
                '{"Running":["alias","bad","bare","good","unl"],"Stopped":["broken","list","noclass"],'
                '"Disabled":["off","pack"]}',
                "true false false",
                # unload() runs after the driver is removed; the class global is undefined.
                "unload unl",
                "unl stopped 4 false false",
                # An error in unload() is logged and the stop completes.
                "log 1 EXT: bad: unload failed [io_error] port busy",
                "bad stopped 3 false false",
                "bad value_error not running",
                "missing value_error not running",
                # The manifest's global is undefined, not the global of the class's own name.
                "alias stopped 2 false false",
                "Inner true",
                "unl started {} true",
                '{"Running":["bare","good","unl"],'
                '"Stopped":["alias","bad","broken","list","noclass"],"Disabled":["off","pack"]}',
            ],
        )


if __name__ == "__main__":
    unittest.main()
