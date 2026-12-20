"""Domain grammar regressions through the streaming public CLI."""
from pathlib import Path
import sys
import unittest

import business


class DomainRounds(unittest.TestCase):
    """Compare incremental edits with fresh builds in reverse file order."""

    setUp = business.Business.setUp
    step = business.Business.step
    no_marker = business.Business.no_marker

    def test_sql_sources(self):
        """USING after DELETE starts a source list, unlike a JOIN key list."""
        sql = '''DELETE FROM ONLY (app.items) i
            USING app.refs r JOIN app.stock s USING (id), app.ledger l
            WHERE i.id = r.id RETURNING i.id, id;
            SELECT * FROM app.items JOIN app.stock USING (id);'''
        self.assertFalse(self.step({'remove.sql': sql}))
        ddl = '''CREATE TABLE app.items(id INT);
            CREATE UNLOGGED TABLE app.refs(id INT);
            CREATE LOCAL TEMPORARY TABLE app.stock(id INT);
            CREATE GLOBAL TEMP TABLE app.ledger(id INT);
            CREATE TABLE id(v INT);'''
        self.assertEqual(self.step({'schema.sql': ddl}), {
            ('writes', 'app.items'): 1, ('reads', 'app.items'): 1,
            ('reads', 'app.refs'): 1, ('reads', 'app.stock'): 2,
            ('reads', 'app.ledger'): 1})
        self.assertFalse(self.step({'schema.sql': None}))

    def test_sql_truncate(self):
        """Modifiers belong to individual targets and function calls stay separate."""
        ddl = 'CREATE TABLE x(id INT); CREATE TABLE app.y(id INT); CREATE TABLE id(v INT);'
        sql = '''TRUNCATE ONLY (app.y), x * RESTART IDENTITY CASCADE;
            TRUNCATE TABLE x, ONLY app.y;
            SELECT TRUNCATE(3.4, id) FROM x;'''
        self.assertEqual(self.step({'ddl.sql': ddl, 'run.sql': sql}), {
            ('writes', 'x'): 2, ('writes', 'app.y'): 2, ('reads', 'x'): 1})

    def test_static_literal(self):
        """Parentheses preserve a static literal and its physical source position."""
        code = '''Процедура Пуск()
            Q = Новый Запрос;
            Q.Текст = (("ВЫБРАТЬ * ИЗ Документ.Счет"));
            Если Q.Текст = ("ВЫБРАТЬ * ИЗ Документ.MARKER") Тогда
                Q.Текст = ("ВЫБРАТЬ * ИЗ Документ.MARKER") + Добавка;
            КонецЕсли;
            X = New Query(("SELECT * FROM Catalog.Items"));
            Y = New Query(("SELECT * FROM Catalog.MARKER") + Extra);
        КонецПроцедуры'''
        self.assertEqual(self.step({'module.bsl': code}), {
            ('reads', 'Документ.Счет'): 1, ('reads', 'Catalog.Items'): 1})
        self.assertEqual([e['line'] for e in self.graph['links']], [3, 7])
        self.no_marker()

    def test_external_tables(self):
        """A cube's dimension table retains the full path to its source."""
        table = 'ВнешнийИсточникДанных.Учет.Таблица.Продажи'
        first = 'ExternalDataSource.Warehouse.Cube.Sales.DimensionTable.Items'
        second = first.replace('.Sales.', '.Orders.')
        self.assertEqual(self.step({'main.sdbl': f'ВЫБРАТЬ * ИЗ {table}, {first}, {second}'}), {
            ('reads', name): 1 for name in (table, first, second)})
        self.assertFalse(self.step({'main.sdbl': 'SELECT * FROM ExternalDataSource.MARKER.Cube.Sales'}))
        self.no_marker()

    def test_append(self):
        """ADD can write to a live temporary table without reviving a dropped one."""
        query = '''ВЫБРАТЬ 1 ПОМЕСТИТЬ ВТ;
            ВЫБРАТЬ 2 ДОБАВИТЬ ВТ;
            SELECT 3 ADD ВТ;
            ВЫБРАТЬ * ИЗ ВТ;
            УНИЧТОЖИТЬ ВТ;
            ВЫБРАТЬ 4 ДОБАВИТЬ ВТ;'''
        self.assertEqual(self.step({'packet.1cq': query}), {('writes', 'ВТ'): 3, ('reads', 'ВТ'): 1})
        self.assertEqual(len({e['target'] for e in self.graph['links']}), 1)


if __name__ == '__main__':
    business.BINARY = Path(sys.argv.pop(1)).resolve()
    unittest.main()
