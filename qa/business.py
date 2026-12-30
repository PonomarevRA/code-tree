"""Independent public-CLI examples and incremental checks for business languages."""
import sys
from collections import Counter
from pathlib import Path
import unittest

TEST_CASES = {
    'bsl': {
        'Main.bsl': 'Процедура Вывести()\n    Отчёты.Сумма(2);\nКонецПроцедуры',
        'CommonModules/Отчёты/Ext/Module.bsl': 'Функция Сумма(А, Б = 0) Экспорт\nВозврат А + Б;\nКонецФункции',
    },
    'oscript': {'Main.os': 'Procedure Run()\n    Save();\nEndProcedure\nProcedure Save()\nEndProcedure'},
    '1cquery': {'Items.sdbl': 'ВЫБРАТЬ Т.Код ИЗ Справочник.Товары КАК Т'},
    'abap': {'report.abap': 'REPORT ztest. PERFORM do_work. FORM do_work. ENDFORM.'},
    'sql': {'run.sql': 'CALL app.sync();', 'api.sql': 'CREATE PROCEDURE app.sync() BEGIN END;'},
    'graphql': {'user.graphql': 'query User { viewer { ...Info } }',
                'shared.gql': 'fragment Info on User { id }'},
}


class Business(unittest.TestCase):
    """Compare graph and compressed facts to a fresh reverse-order build after each edit."""

    def setUp(self):
        """Defer the shared CLI harness import so TEST_CASES can be reused independently."""
        import stream
        stream.BINARY = BINARY
        self.api = stream
        stream.Streaming.setUp(self)

    def step(self, changes):
        """Rebuild, verify and return edges by semantic relation and target name."""
        self.api.Streaming.step(self, changes)
        graph = self.api.invoke(BINARY, 'export', self.snapshot)
        self.graph = graph
        nodes = {n['id']: n for n in graph['nodes']}
        return Counter((e['relation'], nodes[e['target']]['name']) for e in graph['links'])

    def test_mixed(self):
        """Exercise every public example in one graph without cross-language guesses."""
        files = {name: text for case in TEST_CASES.values() for name, text in case.items()}
        result = self.step(files)
        self.assertEqual(result, {('calls', 'Сумма'): 1, ('calls', 'Save'): 1, ('calls', 'do_work'): 1,
                                  ('calls', 'app.sync'): 1, ('reads', 'Справочник.Товары'): 1,
                                  ('uses', 'Info'): 1})
        self.assertEqual({n['provider'] for n in self.graph['nodes']}, {'native-'+k for k in TEST_CASES})

    def test_oscript(self):
        """Group OneScript modules and direct class allocations by application root."""
        body = """Процедура Запуск()
            ОбщиеМетоды.Сохранить();
            Объект = Новый Менеджер;
            Объект.Загрузить();
            Другой = Новый Менеджер().Получить();
            Другой.Загрузить();
        КонецПроцедуры
        Запуск();"""
        module = 'Процедура Сохранить() Экспорт КонецПроцедуры'
        cls = 'Процедура Загрузить() Экспорт КонецПроцедуры'
        first = {('calls', 'Запуск'): 1}
        self.assertEqual(self.step({'src/main.os': body, 'other/Модули/ОбщиеМетоды.os': module,
                                    'other/Классы/Менеджер.os': cls}), first)
        result = self.step({'src/Модули/ОбщиеМетоды.os': module, 'src/Классы/Менеджер.os': cls})
        self.assertEqual(result, first | {('calls', 'Сохранить'): 1, ('calls', 'Загрузить'): 1})
        self.assertEqual(self.step({'src/Модули/ОбщиеМетоды.os': None, 'src/Классы/Менеджер.os': None}), first)

    def test_bsl_exports(self):
        """Late export, folded Ё, same basename, shadowing, wrong arity and deletion."""
        main = '''Процедура Вызов()
            ОТЧЁТЫ.сумма(2); Отчёты.Сумма(); ОТЧЁТЫ.Сумма(1, 2, 3);
            Локальная(); Неизвестно.Локальная(); Документ.Сумма(2);
        КонецПроцедуры
        Процедура Тень(Отчёты) Отчёты.Сумма(2); КонецПроцедуры
        Процедура Локальная() КонецПроцедуры'''
        name = 'CommonModules/Отчёты/Ext/Module.bsl'
        code = TEST_CASES['bsl'][name]
        local = {('calls', 'Локальная'): 1}
        self.assertEqual(self.step({'M.bsl': main, 'Documents/Документ/Ext/Module.bsl': code,
                                    'CommonModules/Другой/Ext/Module.bsl': code}), local)
        self.assertEqual(self.step({name: code}), local | {('calls', 'Сумма'): 1})
        self.assertEqual(self.step({name: code.replace('Экспорт', '')}), local)
        self.assertEqual(self.step({name: None}), local)

    def test_query(self):
        """Treat 1C metadata paths and temporary tables as data, including BSL query strings."""
        text = '''Процедура Отчёт()
            Текст = "ВЫБРАТЬ * ИЗ Документ.MARKER";
            Q = Новый Запрос;
            Q.Текст = "ВЫБРАТЬ ""ИЗ Документ.MARKER"" КАК Поле
            |ИЗ Справочник.Товары КАК Т
            |ЛЕВОЕ СОЕДИНЕНИЕ Документ.Заказы КАК З ПО Т.Код = З.Код";
        КонецПроцедуры'''
        query = 'ВЫБРАТЬ * ПОМЕСТИТЬ ВТ ИЗ Справочник.Товары; ВЫБРАТЬ * ИЗ ВТ'
        result = self.step({'x.bsl': text, 'a.1cq': query, 'b.1cquery': query})
        self.assertEqual(result, {('reads', 'Справочник.Товары'): 3, ('reads', 'Документ.Заказы'): 1,
                                  ('writes', 'ВТ'): 2, ('reads', 'ВТ'): 2})
        self.no_marker()

    def no_marker(self):
        """Check decoded facts as compression could hide a plaintext marker."""
        from cache_check import rows
        self.assertNotIn('MARKER', str(self.graph))
        for row in rows(self.snapshot):
            self.assertNotIn(b'MARKER', row)

    def test_abap(self):
        """A dynamic function call and a private static method must not resolve."""
        report = """REPORT test.
* PERFORM MARKER.
CALL FUNCTION 'Z_WORK'.
CALL FUNCTION unknown.
CALL METHOD zcl_tools=>save.
zcl_tools=>hidden( ).
WRITE 'MARKER( )'. " MARKER( )
"""
        platform = """CLASS zcl_tools DEFINITION.
            PUBLIC SECTION. CLASS-METHODS save.
            PRIVATE SECTION. CLASS-METHODS hidden.
            ENDCLASS.
            CLASS zcl_tools IMPLEMENTATION.
            METHOD save. ENDMETHOD.
            METHOD hidden. ENDMETHOD.
            ENDCLASS."""
        self.assertFalse(self.step({'main.abap': report}))
        self.assertEqual(self.step({'tool.abap': platform, 'fun.abap': 'FUNCTION z_work. ENDFUNCTION.'}),
                         {('calls', 'z_work'): 1, ('calls', 'save'): 1})
        self.no_marker()
        self.assertFalse(self.step({'tool.abap': None, 'fun.abap': None}))

    def test_sql(self):
        """Distinguish reads, writes, calls and dynamic SQL across schema boundaries."""
        script = """CREATE VIEW app.active AS SELECT app.rounded(cost) FROM app.items;
            INSERT INTO app.items(cost) VALUES (1);
            UPDATE app.items SET cost=3;
            DELETE FROM app.items;
            SELECT * FROM app.active JOIN app.items ON true;
            SELECT * FROM other.items;
            WITH items AS (SELECT 1) SELECT * FROM items;
            -- CALL MARKER()
            SELECT 'MARKER()'; SELECT $$ FROM app.MARKER $$;
            CALL app.flush();
        """
        self.assertEqual(self.step({'use.sql': script}), {('reads', 'app.active'): 1})
        defs = """CREATE TABLE app.items(cost INT); CREATE TABLE items(id INT);
            CREATE FUNCTION app.rounded(a INT) RETURNS INT RETURN a;
            CREATE PROCEDURE app.flush() BEGIN SELECT * FROM app.items; END;"""
        result = self.step({'defs.sql': defs})
        self.assertEqual(result, {('reads', 'app.items'): 3, ('writes', 'app.items'): 3,
                                  ('reads', 'app.active'): 1, ('calls', 'app.rounded'): 1,
                                  ('calls', 'app.flush'): 1})
        self.no_marker()
        self.assertEqual(self.step({'defs.sql': None}), {('reads', 'app.active'): 1})

    def test_sql_independent_scripts(self):
        """A new copy cannot steal the earlier script's DML. A third file remains ambiguous."""
        create = 'CREATE TABLE 計算機 (id int);'
        body = create + 'INSERT INTO 計算機 VALUES(1); SELECT * FROM 計算機;'
        self.assertEqual(self.step({'a.sql': body}), {('writes', '計算機'): 1, ('reads', '計算機'): 1})
        self.assertEqual(self.step({'b.sql': body, 'c.sql': 'SELECT * FROM 計算機;'}),
                         {('writes', '計算機'): 2, ('reads', '計算機'): 2})
        nodes = {n['id']: n for n in self.graph['nodes']}
        for edge in self.graph['links']:
            self.assertEqual(nodes[edge['source']]['file'], nodes[edge['target']]['file'])
        for suffix in ('DROP TABLE 計算機;', 'ROLLBACK;', 'ABORT;', "PREPARE TRANSACTION 'x';", create,
                       '\n\\if true\n\\endif\n\\connect other\n', '\n\\if true\n\\endif\n\\c other\n'):
            self.assertEqual(self.step({'b.sql': create + suffix + 'SELECT * FROM 計算機;'}),
                             {('writes', '計算機'): 1, ('reads', '計算機'): 1})
        skipped = '\n\\if false\n\\connect other\n\\endif\n'
        self.assertEqual(self.step({'b.sql': create + skipped + 'SELECT * FROM 計算機;'}),
                         {('writes', '計算機'): 1, ('reads', '計算機'): 2})
        temp = 'BEGIN; CREATE TEMP TABLE 計算機 (a int) ON COMMIT DROP; SELECT * FROM 計算機;'
        self.assertEqual(self.step({'b.sql': temp + 'COMMIT; SELECT * FROM 計算機;'}),
                         {('writes', '計算機'): 1, ('reads', '計算機'): 2})
        for script, reads in [(create + 'BEGIN;', 2), ('BEGIN;' + create, 1)]:
            self.assertEqual(self.step({'b.sql': script + "PREPARE TRANSACTION 'x'; SELECT * FROM 計算機;"}),
                             {('writes', '計算機'): 1, ('reads', '計算機'): reads})

    def test_unavailable_single_table(self):
        """A unique catalog target must not revive an expired local table."""
        create = 'CREATE TABLE sample(id int);\n'
        read = 'SELECT * FROM sample;\n'
        for begin, end in [('', 'DROP TABLE sample;'), ('', 'DROP TABLE IF EXISTS x, sample;'),
                           ('BEGIN;', 'ABORT;'), ('BEGIN;', 'ROLLBACK;'),
                           ('BEGIN;', "PREPARE TRANSACTION 'work';"),
                           ('', '\\if true\n\\connect other\n\\endif')]:
            with self.subTest(end=end):
                script = begin + create + read + end + '\n' + read + 'UPDATE sample SET id=0;'
                self.assertEqual(self.step({'a.sql': script}), {('reads', 'sample'): 1})
        temp = 'BEGIN; CREATE TEMP TABLE sample(id int) ON COMMIT DROP;\n'
        self.assertEqual(self.step({'a.sql': temp + read + 'COMMIT;' + read}), {('reads', 'sample'): 1})
        for action in ['DROP TABLE other;', 'BEGIN; DROP TABLE sample; ROLLBACK;',
                       'DROP TABLE sample;' + create, '\\if false\n\\connect other\n\\endif']:
            self.assertEqual(self.step({'a.sql': create + read + action + '\n' + read}),
                             {('reads', 'sample'): 2})
        for rollback in ['ROLLBACK TO s;', 'ROLLBACK WORK TO SAVEPOINT s;']:
            script = 'BEGIN;' + create + 'SAVEPOINT s;' + read + rollback + 'COMMIT;' + read
            self.assertEqual(self.step({'a.sql': script}), {('reads', 'sample'): 2})

    def test_sql_delayed_visibility(self):
        """Distinguish matching two-phase commits, rollback, and reuse of the same database."""
        create = 'CREATE TABLE sample(id int);\n'
        read = 'SELECT * FROM sample;\n'
        prepared = "BEGIN;" + create + "PREPARE TRANSACTION 'make';" + read
        prepared += "BEGIN; CREATE TABLE other(id int); PREPARE TRANSACTION 'different';"
        prepared += "COMMIT PREPARED 'different';" + read + "COMMIT PREPARED 'make';" + read
        prepared += "BEGIN; DROP TABLE sample; PREPARE TRANSACTION 'remove';"
        prepared += "COMMIT PREPARED 'remove';" + read
        self.assertEqual(self.step({'a.sql': prepared}), {('reads', 'sample'): 1})
        same_db = '\\if true\n\\c -\n\\endif\n'
        self.assertEqual(self.step({'a.sql': create + same_db + read}), {('reads', 'sample'): 1})
        temp = 'CREATE TEMP TABLE sample(id int);\n'
        self.assertFalse(self.step({'a.sql': temp + same_db + read}))
        for action in ['SET SESSION CHARACTERISTICS AS TRANSACTION READ ONLY; DROP TABLE sample;',
                       'BEGIN; SAVEPOINT s; DROP TABLE sample; ROLLBACK TO s; COMMIT;']:
            self.assertEqual(self.step({'a.sql': create + action + read}), {('reads', 'sample'): 1})

    def test_abap_templates(self):
        """An interface method owns real calls but not expressions in nested templates."""
        text = """CLASS zcl IMPLEMENTATION.
        METHOD if_app~main.
            DATA(message) = |{ COND #( WHEN ok THEN |MARKER()| ) }|.
            me->local( ).
        ENDMETHOD.
        METHOD local. ENDMETHOD.
        ENDCLASS."""
        self.assertEqual(self.step({'app.abap': text}), {('calls', 'local'): 1})
        self.assertEqual(self.graph['nodes'][0]['name'], 'main')
        self.no_marker()

    def test_control_and_aliases(self):
        """END IF keeps its enclosing procedure. A nested CTE cannot hide its outer table."""
        raw = """CREATE TABLE q(v INT); CREATE TABLE x(v INT);
            CREATE PROCEDURE go() BEGIN
                IF 1=1 THEN SELECT * FROM q; END IF;
                SELECT * FROM x;
            END;
            CALL go(1);
            CREATE TABLE t(a INT);
            SELECT * FROM t WHERE EXISTS (WITH t AS (SELECT 1) SELECT * FROM t);
        """
        self.assertEqual(self.step({'go.sql': raw}), {('reads', 'q'): 1, ('reads', 'x'): 1, ('reads', 't'): 1})
        nodes = {n['id']: n for n in self.graph['nodes']}
        owners = {nodes[e['target']]['name']: nodes[e['source']]['name'] for e in self.graph['links']}
        self.assertEqual(owners, {'q': 'go', 'x': 'go', 't': 'SELECT'})

    def test_graphql_schema(self):
        """Schema definitions must not create fake anonymous operations."""
        self.step({'schema.gql': 'type Query { foo: Int } input Filter { size: Int! } query Get { foo }'})
        self.assertEqual([n['name'] for n in self.graph['nodes']], ['Get'])

    def test_graphql(self):
        """Do not resolve differently cased or duplicate fragments or parse string arguments."""
        query = '''query A { viewer(name: "...MARKER") { ...Info ...info ... on User { id } } }'''
        fragment = TEST_CASES['graphql']['shared.gql']
        self.assertFalse(self.step({'a.gql': query}))
        self.assertEqual(self.step({'b.gql': fragment}), {('uses', 'Info'): 1})
        self.no_marker()
        self.assertFalse(self.step({'c.gql': fragment}))
        self.assertEqual(self.step({'c.gql': None}), {('uses', 'Info'): 1})


if __name__ == '__main__':
    BINARY = Path(sys.argv.pop(1)).resolve()
    unittest.main()
