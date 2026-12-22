"""Run the real APT selector and simulate its transaction on isolated data."""
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

HELPER = sys.argv.pop(1)


class ResidualPurge(unittest.TestCase):
    def test_purge(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            arch = subprocess.check_output(["dpkg", "--print-architecture"], text=True).strip()
            config = root / "apt.conf"
            config.write_text(f'''
APT::Get::Simulate "true";
Dir::State::status "{root}/status";
Dir::State::lists "{root}/lists";
Dir::State::extended_states "{root}/extended_states";
Dir::Etc::sourcelist "{root}/sources.list";
Dir::Etc::sourceparts "{root}/empty";
Dir::Etc::parts "{root}/empty";
Dir::Cache::pkgcache "";
Dir::Cache::srcpkgcache "";
''')
            (root / "updates").mkdir()
            (root / "empty").mkdir()
            (root / "lists").mkdir()
            (root / "sources.list").write_text("deb http://fixture.invalid stable main\n")
            index = root / f"lists/fixture.invalid_dists_stable_main_binary-{arch}_Packages"
            index.write_text(f"Package: indexed\nVersion: 2\nArchitecture: {arch}\n"
                             "Essential: yes\nFilename: pool/indexed.deb\n\n")
            status = root / "status"

            def record(name, flags="", state="deinstall ok config-files"):
                return (f"Package: {name}\nStatus: {state}\nArchitecture: {arch}\n"
                        f"Version: 1\nDescription: fixture\n{flags}\n")

            excluded = (record("essential", "Essential: yes\n")
                        + record("protected", "Protected: yes\n")
                        + record("important", "Important: yes\n")
                        + record("apt") + record("indexed")
                        + record("installed", state="install ok installed")
                        + record("held", state="hold ok config-files"))
            env = dict(os.environ, APT_CONFIG=str(config), DPKG_ADMINDIR=str(root), LC_ALL="C")

            # Confirm the fixture actually reproduces the repository-only refusal.
            status.write_text(excluded)
            refused = subprocess.run(["apt-get", "-s", "purge", "-y", "--", "indexed"],
                                     capture_output=True, text=True, env=env)
            self.assertNotEqual(refused.returncode, 0)
            self.assertIn("--allow-remove-essential", refused.stderr)

            def simulate(records):
                status.write_text(records)
                return subprocess.check_output(
                    [HELPER, "purge-residual", "--simulate"], text=True, env=env)

            output = simulate(excluded + record("ordinary")
                              + record("app++").replace(f"Architecture: {arch}", "Architecture: all"))
            purges = [line.split()[1] for line in output.splitlines() if line.startswith("Purg ")]
            self.assertCountEqual(purges, ["ordinary", "app++"])
            self.assertNotIn("Purg ", simulate(excluded))

            # APT's Catalan translation changes even the option name in the
            # refusal message. Exercise it when a non-C locale is available.
            locales = subprocess.check_output(["locale", "-a"], text=True).splitlines()
            for locale in locales:
                if locale.lower().endswith(".utf8") and not locale.startswith("C."):
                    env.update(LC_ALL=locale, LANGUAGE="ca")
                    self.assertIn("Purg ordinary", simulate(excluded + record("ordinary")))
                    break


if __name__ == "__main__":
    unittest.main()
