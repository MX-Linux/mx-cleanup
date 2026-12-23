"""Exercise packaging hooks against temporary directories only."""
import pathlib
import subprocess
import tempfile
import unittest


class ScheduleMigration(unittest.TestCase):
    def test_arch_removal(self):
        repo = pathlib.Path(__file__).resolve().parents[1]
        for hook in ("arch/mx-cleanup.install", "mx-cleanup.install"):
            with self.subTest(hook=hook), tempfile.TemporaryDirectory() as root:
                # Debian source archives may omit Arch packaging files.
                if not (repo / hook).exists():
                    self.skipTest(f"Arch packaging hook not included: {hook}")
                root = pathlib.Path(root)
                for period in ("daily", "weekly", "monthly", "d"):
                    directory = root / "etc" / f"cron.{period}"
                    directory.mkdir(parents=True)
                    for name in ("mx-cleanup", "mx-cleanup.alice", "mx-cleanup-alice"):
                        (directory / name).write_text("# This file was created by MX Cleanup\n")
                    (directory / "mx-cleanup-report").write_text("#!/bin/sh\nexit 0\n")
                scripts = root / "usr/bin"
                scripts.mkdir(parents=True)
                for name in ("mx-cleanup-script", "mx-cleanup-script.alice",
                             "mx-cleanup-system-script"):
                    (scripts / name).write_text("# This file was created by MX Cleanup\n")
                text = (repo / hook).read_text()
                text = text.replace("/etc/cron.", f"{root}/etc/cron.")
                text = text.replace("/usr/bin/", f"{root}/usr/bin/")
                text = text.replace(f"^@reboot root {root}/usr/bin/", "^@reboot root /usr/bin/")
                subprocess.run(["sh", "-c", text + "\npost_remove\n"], check=True)
                remaining = sorted(p.name for p in root.glob("etc/cron.*/mx-cleanup*"))
                self.assertEqual(remaining, ["mx-cleanup-report"] * 4)
                self.assertFalse(list(scripts.iterdir()))

    def test_cache_upgrade(self):
        repo = pathlib.Path(__file__).resolve().parents[1]
        for hook in ("debian/postinst", "arch/mx-cleanup.install", "mx-cleanup.install"):
            if not (repo / hook).exists():
                continue
            with self.subTest(hook=hook), tempfile.TemporaryDirectory() as root:
                root = pathlib.Path(root)
                header = "#!/bin/sh\n# This file was created by MX Cleanup\n"
                prefix = "find '/home/alice/.cache' -mindepth 1 ! -path '/home/alice/.cache/thumbnails*'"
                suffix = " -type f -delete 2>/dev/null\n"
                aged = "runuser -u 'alice' -- " + prefix + " -atime +2 -mtime +2" + suffix
                custom = prefix + " -atime +3 -mtime +4" + suffix
                daily = root / "etc/cron.daily/mx-cleanup-alice"
                daily.parent.mkdir(parents=True)
                legacy = prefix.replace("'/home/alice/.cache'", "/home/alice/.cache")
                older = "".join(legacy + age + " -delete" + redirect + "\n"
                                for redirect in ("", " 2>/dev/null")
                                for age in ("", " -atime +5 -mtime +5"))
                daily.write_text(header + aged + custom + older)
                reboot = root / "usr/bin/mx-cleanup-script.alice"
                reboot.parent.mkdir(parents=True)
                reboot.write_text(header + prefix + suffix)
                local = daily.with_name("mx-cleanup-local")
                local.write_text(aged)
                hook_text = (repo / hook).read_text().replace("/etc/cron.", f"{root}/etc/cron.")
                hook_text = hook_text.replace("/usr/bin/", f"{root}/usr/bin/")
                if hook == "debian/postinst":
                    helper = "/usr/libexec/mx-cleanup/helper"
                else:
                    helper = "/usr/lib/mx-cleanup/helper"
                    hook_text += "\npost_upgrade\n"
                for _ in range(2):
                    subprocess.run(["sh", "-ec", hook_text, hook, "configure"], check=True)
                command = f"'{helper}' clean-cache delete 'alice' "
                migrated = (command + "0\n" + command + "5\n") * 2
                self.assertEqual(daily.read_text(), header + command + "2\n" + custom + migrated)
                self.assertEqual(reboot.read_text(), header + command + "0\n")
                self.assertEqual(local.read_text(), aged)

    def test_purge_upgrade(self):
        repo = pathlib.Path(__file__).resolve().parents[1]
        with tempfile.TemporaryDirectory() as root:
            root = pathlib.Path(root)
            old = "dpkg -l | awk '/^rc/ { print $2 }' | xargs -r apt-get purge -y"
            new = "/usr/libexec/mx-cleanup/helper purge-residual"
            header = "#!/bin/sh\n# This file was created by MX Cleanup\n"
            scripts = [root / path for path in (
                "usr/bin/mx-cleanup-system-script", "usr/bin/mx-cleanup-script",
                "usr/bin/mx-cleanup-script.alice", "etc/cron.daily/mx-cleanup.alice")]
            for script in scripts:
                script.parent.mkdir(parents=True, exist_ok=True)
                script.write_text(header + old + "\n" + old + " # customized\n")
                script.chmod(0o750)
            unrelated = root / "usr/bin/mx-cleanup-script.bob"
            unrelated.write_text(old + "\n")
            target = root / "target"
            target.write_text(header + old + "\n")
            link = root / "usr/bin/mx-cleanup-script.link"
            link.symlink_to(target)
            hook = (repo / "debian/postinst").read_text()
            hook = hook.replace("/etc/cron.", f"{root}/etc/cron.").replace("/usr/bin/", f"{root}/usr/bin/")
            for _ in range(2):
                subprocess.run(["sh", "-c", hook, "postinst", "configure"], check=True)
            scripts[-1] = scripts[-1].with_name("mx-cleanup-alice")
            for script in scripts:
                self.assertEqual(script.read_text(), header + new + "\n" + old + " # customized\n")
                self.assertEqual(script.stat().st_mode & 0o777, 0o750)
            self.assertEqual(unrelated.read_text(), old + "\n")
            self.assertTrue(link.is_symlink())
            self.assertEqual(target.read_text(), header + old + "\n")

    def test_upgrade_and_removal(self):
        repo = pathlib.Path(__file__).resolve().parents[1]
        with tempfile.TemporaryDirectory() as root:
            root = pathlib.Path(root)
            scripts = root / "usr/bin"
            scripts.mkdir(parents=True)
            reboot_script = scripts / "mx-cleanup-script.alice.smith"
            reboot_script.write_text("#!/bin/sh\n# This file was created by MX Cleanup\nexit 0\n")
            for period in ("daily", "weekly", "monthly", "d"):
                directory = root / "etc" / f"cron.{period}"
                directory.mkdir(parents=True)
                for name in ("alice.smith", "alice_2esmith", "u-123abc"):
                    old = directory / f"mx-cleanup.{name}"
                    content = ("@reboot root /usr/bin/mx-cleanup-script.alice.smith\n"
                               if period == "d" else
                               "#!/bin/sh\n# This file was created by MX Cleanup\nexit 0\n")
                    old.write_text(content)
                    old.chmod(0o644 if period == "d" else 0o755)
                (directory / "mx-cleanup.unrelated").write_text("unrelated\n")
                (directory / "mx-cleanup.existing").write_text(
                    "# This file was created by MX Cleanup\nold\n")
                (directory / "mx-cleanup-existing").write_text("new\n")

            def run_hook(name, argument):
                text = (repo / "debian" / name).read_text()
                text = text.replace("/etc/cron.", f"{root}/etc/cron.")
                text = text.replace("/usr/bin/", f"{root}/usr/bin/")
                text = text.replace(f"^@reboot root {root}/usr/bin/", "^@reboot root /usr/bin/")
                subprocess.run(["sh", "-c", text, name, argument], check=True)

            run_hook("postinst", "configure")
            run_hook("postinst", "configure")  # Idempotent, preserves newer entries.
            for period in ("daily", "weekly", "monthly", "d"):
                directory = root / "etc" / f"cron.{period}"
                for name in ("alice_2esmith", "alice_5f2esmith", "u-123abc"):
                    new = directory / f"mx-cleanup-{name}"
                    self.assertTrue(new.is_file())
                    self.assertEqual(new.stat().st_mode & 0o777,
                                     0o644 if period == "d" else 0o755)
                self.assertFalse((directory / "mx-cleanup.alice.smith").exists())
                self.assertEqual((directory / "mx-cleanup-existing").read_text(), "new\n")
                self.assertTrue((directory / "mx-cleanup.unrelated").exists())
            self.assertIn("/usr/bin/mx-cleanup-script.alice.smith",
                          (root / "etc/cron.d/mx-cleanup-alice_2esmith").read_text())
            self.assertTrue(reboot_script.exists())
            run_hook("postrm", "remove")
            remaining = sorted(p.name for p in root.glob("etc/cron.*/mx-cleanup*"))
            self.assertEqual(remaining, sorted(["mx-cleanup-existing", "mx-cleanup.unrelated"] * 4))
            self.assertFalse(reboot_script.exists())


if __name__ == "__main__":
    unittest.main()
