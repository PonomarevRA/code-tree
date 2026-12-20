import re


def find_tag(text):
    return re.search(r"(?P<tag>[A-Z]+)-(?P=tag)", text)
