import json
import unittest
from pathlib import Path


ROOT = Path(__file__).resolve().parents[2]


def read_json(path):
    return json.loads((ROOT / path).read_text(encoding="utf-8"))


class WebDependencyManifestTests(unittest.TestCase):
    def test_runtime_dependencies_match_direct_production_dependencies(self):
        web = read_json("dependency-manifest.json")["web_frontend"]
        declared = read_json(web["manifest"])["dependencies"]
        locked = read_json(web["lockfile"])["packages"][""]["dependencies"]

        # Compare the lockfile root, not every transitive or development package.
        self.assertEqual(declared, locked)
        self.assertCountEqual(web["runtime_dependencies"], declared.keys())
