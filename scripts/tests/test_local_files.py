from pathlib import Path
import sys
import tempfile
import unittest


@unittest.skipUnless(sys.platform == "win32", "Requires Windows file handles")
class LocalFilesTests(unittest.TestCase):
    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.path = Path(folder.name)
        from vdxr_local_files import is_local_file, local_directory, read_local_bytes

        self.is_local_file = is_local_file
        self.local_directory = local_directory
        self.read_local_bytes = read_local_bytes

    def test_readable_metadata_while_client_has_writable_handle(self):
        file = self.path / "metadata.txt"
        file.write_bytes(b"valid")
        with file.open("r+b"):
            self.assertTrue(self.is_local_file(file))
            self.assertEqual(self.read_local_bytes(file, 5), b"valid")
            self.assertIsNone(self.read_local_bytes(file, 4))

    def test_read_rejects_a_file_that_changes_size_after_open(self):
        from unittest.mock import patch
        file = self.path / "metadata.txt"
        file.write_bytes(b"abc")
        for observed in (2, 4):
            with patch("vdxr_local_files._file_size", return_value=observed):
                self.assertIsNone(self.read_local_bytes(file, 20))

    def test_large_directory_does_not_drop_later_pages(self):
        names = {f"artwork-{i:04d}.json" for i in range(175)}
        for name in names:
            (self.path / name).touch()
        with self.local_directory(self.path) as directory:
            self.assertEqual({p.name for p in directory.iterdir()}, names)

    def test_reads_exact_limit_and_uses_binary_mode(self):
        file = self.path / "metadata.txt"
        file.write_bytes(b"a\r\n\x1ab")
        self.assertEqual(self.read_local_bytes(file, 5), b"a\r\n\x1ab")
        self.assertIsNone(self.read_local_bytes(file, 4))
        self.assertTrue(self.is_local_file(file))
        self.assertFalse(self.is_local_file(self.path))

    def test_rejects_nonlocal_and_special_paths(self):
        for file in (Path(r"relative.txt"), Path(r"\\invalid.example\share\manifest.json"),
                     self.path / ".." / "file", self.path / "CON.txt", self.path / "name:stream"):
            with self.subTest(file=file):
                self.assertIsNone(self.read_local_bytes(file, 50))

    def test_rejects_junction_without_following_it(self):
        import _winapi

        target = self.path / "target"
        target.mkdir()
        file = target / "metadata.txt"
        file.write_bytes(b"fixture")
        junction = self.path / "junction"
        _winapi.CreateJunction(str(target), str(junction))
        self.addCleanup(junction.rmdir)
        self.assertIsNone(self.read_local_bytes(junction / file.name, 50))
        self.assertFalse(self.is_local_file(junction / file.name))
        with self.local_directory(junction) as directory:
            self.assertIsNone(directory)

    def test_enumerates_by_handle_and_releases_directory(self):
        manifests = self.path / "manifests"
        manifests.mkdir()
        for name in ("VR.JSON", "other.txt"):
            (manifests / name).write_bytes(b"fixture")
        with self.local_directory(manifests) as directory:
            self.assertIsNotNone(directory)
            self.assertEqual([path.name for path in directory.glob("*.json")], ["VR.JSON"])
            self.assertCountEqual([path.name for path in directory.iterdir()], ["VR.JSON", "other.txt"])
            with self.assertRaises(PermissionError):
                manifests.rename(self.path / "moved")
        manifests.rename(self.path / "moved")
