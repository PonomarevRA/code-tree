def load_catalog(db):
    return db.execute("SELECT sku FROM catalog")
