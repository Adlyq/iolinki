#!/usr/bin/env python3
import tempfile
import unittest
from pathlib import Path
from check_iar_project import check, library_sources

class ProjectPaths(unittest.TestCase):
    def test_valid_then_missing_source(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            source = root / "main.c"
            source.write_text("int main(void) {return 0;}")
            project = root / "test.ewp"
            project.write_text('<project><group><file><name>$PROJ_DIR$\\main.c</name></file></group></project>')
            self.assertEqual(check(project, root, root), 1)
            source.unlink()
            with self.assertRaises(ValueError): check(project, root, root)
    def test_unresolved_variable_fails(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            project = root / "test.ewp"
            project.write_text('<project><group><file><name>$UNKNOWN$\\main.c</name></file></group></project>')
            with self.assertRaises(ValueError): check(project, root, root)


class LibrarySourceCoverage(unittest.TestCase):
    """The native project keeps its own source list, so it drifts silently."""

    def _repo(self, directory, listed_sources):
        """Build a fake tree: <root>/CMakeLists.txt + <root>/src/*.c + .ewp."""
        root = Path(directory)
        src = root / "src"
        src.mkdir()
        for name in ("device.c", "pump_schedule.c"):
            (src / name).write_text("/* unit */\n")
        (root / "CMakeLists.txt").write_text(
            "set(IOLINK_SOURCES\n"
            + "".join(f"    ${{CMAKE_CURRENT_SOURCE_DIR}}/src/{n}\n" for n in ("device.c", "pump_schedule.c"))
            + ")\n"
        )
        # The real project lives three levels below the repository root.
        project_dir = root / "examples" / "board" / "iar"
        project_dir.mkdir(parents=True)
        files = "".join(
            f"<file><name>$PROJ_DIR$\\..\\..\\..\\src\\{n}</name></file>\n" for n in listed_sources
        )
        project = project_dir / "test.ewp"
        project.write_text(f"<project><group>{files}</group></project>")
        return project, root / "CMakeLists.txt"

    def test_library_sources_parse_from_cmake(self):
        with tempfile.TemporaryDirectory() as directory:
            _, cmake = self._repo(directory, [])
            self.assertEqual(
                [str(p) for p in library_sources(cmake)],
                ["src/device.c", "src/pump_schedule.c"],
            )

    def test_missing_library_source_is_reported(self):
        with tempfile.TemporaryDirectory() as directory:
            project, cmake = self._repo(directory, ["device.c"])
            # Without the coverage check the tree is structurally fine.
            check(project, Path(directory), Path(directory))
            with self.assertRaises(ValueError) as raised:
                check(project, Path(directory), Path(directory), cmake)
            self.assertIn("pump_schedule.c", str(raised.exception))

    def test_complete_project_passes(self):
        with tempfile.TemporaryDirectory() as directory:
            project, cmake = self._repo(directory, ["device.c", "pump_schedule.c"])
            check(project, Path(directory), Path(directory), cmake)


if __name__ == "__main__":
    unittest.main()
