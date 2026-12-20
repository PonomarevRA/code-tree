from service import clean as prepare


def run(value):
    """Use an imported alias and retain a separate edge per occurrence."""
    return prepare(value) + prepare(value)
