"""Write isolated synthetic inputs for QA and optional benchmarks."""


def mirror(root, files):
    """Write only the fixture files into an empty directory before timing."""
    root.mkdir()
    for name, data in files.items():
        path = root / name
        if not path.resolve().is_relative_to(root):
            raise ValueError(name)
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_bytes(data)
