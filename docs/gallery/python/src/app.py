from helpers import normalize as clean


def title(value):
    return clean(value) or clean("draft")
