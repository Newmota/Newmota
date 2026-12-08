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

# The firmware's path module and newmota.add_driver(), replaced by host stand-ins. The test
# class keeps the extensions in a temporary directory instead of /ext/.
RUNNER = """
import global
import sys
sys.path().push(_argv[2])
var drivers = []
var newmota = module("newmota")
newmota.add_driver = def (d) drivers.push(d) end
global.newmota = newmota
compile(open(_argv[1]).read())()
var Base = global.Extensions
class Test : Base
  static dir = _argv[2]
end
var extensions = Test()
for id : ["good", "good", "bare", "broken", "list", "noclass"]
  try
    extensions.start(id, extensions.dir + id + ".be", "C_" + id)
    print(id, "started", extensions._ext[id].settings, drivers[-1] == extensions._ext[id])
  except .. as error, message
    print(id, error, message)
  end
end
"""

EXTENSION = """class C_{id}
  var settings
  def init(settings) self.settings = settings end
end
"""


class ExtensionClassTest(unittest.TestCase):
    def test_start(self):
        with tempfile.TemporaryDirectory() as name:
            directory = Path(name)
            (directory / "path.be").write_text(
                "import os\nvar path = module('path')\n"
                "path.exists = def (p) return os.path.exists(p) end\nreturn path\n"
            )
            for extension in ("good", "bare", "broken", "list"):
                (directory / f"{extension}.be").write_text(EXTENSION.format(id=extension))
            (directory / "noclass.be").write_text("")
            (directory / "good.json").write_text('{"interval":5}')
            (directory / "broken.json").write_text('{"interval":')
            (directory / "list.json").write_text("[5]")
            (directory / "runner.be").write_text(RUNNER)
            result = subprocess.run(
                [
                    sys.executable,
                    "-m",
                    "berry_port",
                    "-s",
                    "-g",
                    str(directory / "runner.be"),
                    str(SOURCE),
                    str(directory) + "/",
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
            ],
        )


if __name__ == "__main__":
    unittest.main()
