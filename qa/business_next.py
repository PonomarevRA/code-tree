"""Public business-language regressions for modules, queries and dialects."""
from pathlib import Path
import sys
import unittest

import business


class Cases(unittest.TestCase):
    """Compare updates to cold, reversed-input rebuilds through the public CLI."""

    setUp = business.Business.setUp
    step = business.Business.step
    no_marker = business.Business.no_marker

    def test_scope(self):
        """Module variables, complex parameters and loop targets hide imported names."""
        main = '''Перем Общая Экспорт, Модуль;
        Асинх Процедура Тест(&Параметр(Ключ = "С") Сервис)
            Перем Временная, Отчёты;
            Модуль.Счёт(); Отчёты.Счёт(); Сервис.Счёт();
            Для Каждого Товар Из Набор Цикл Товар.Счёт(); КонецЦикла;
            Покупки.Счёт();
        КонецПроцедуры'''
        files = {'CommonModules/' + name + '/Module.bsl': 'Процедура Счёт() Экспорт КонецПроцедуры'
                 for name in ('Модуль', 'Отчёты', 'Сервис', 'Товар', 'Покупки')}
        self.assertEqual(self.step(files | {'Main.bsl': main}), {('calls', 'Счёт'): 1})
        self.assertFalse(self.step({'CommonModules/Покупки/Module.bsl': None}))

    def test_local_receiver(self):
        """A self receiver selects exported methods of this object only."""
        code = '''Процедура Пуск()
            ЭтотОбъект.Сохранить(); ThisObject.Save(1); ThisObject.Save();
            Другой.ЭтотОбъект.Сохранить(); ЭтотОбъект.Скрытый();
        КонецПроцедуры
        Процедура Сохранить() Экспорт КонецПроцедуры
        Procedure Save(Val X) Export EndProcedure
        Процедура Скрытый() КонецПроцедуры'''
        self.assertEqual(self.step({'ObjectModule.bsl': code}),
                         {('calls', 'Сохранить'): 1, ('calls', 'Save'): 1})
        self.assertFalse(self.step({'ObjectModule.bsl': code.replace('Экспорт', '').replace('Export', '')}))

    def test_constructor(self):
        """Resolve direct assigned instances and immediate OneScript class receivers only."""
        body = '''Procedure Main()
            New Box(42).Save();
            New Box(42).Fetch().Save();
            Temp = New Box; Temp.Save();
            Dropped = New Box; Dropped = Source; Dropped.Save();
        EndProcedure'''
        cl = 'Procedure Save() Export EndProcedure'
        self.assertEqual(self.step({'run.os': body, 'Classes/Box.os': cl}), {('calls', 'Save'): 2})
        self.assertFalse(self.step({'Classes/Box.os': None}))

    def test_keyword_members(self):
        """A keyword after a dot does not delimit another method."""
        body = '''Procedure Run() Info.Function(); Info.EndProcedure(); NextStep(); EndProcedure
                  Procedure NextStep() EndProcedure'''
        self.assertEqual(self.step({'run.os': body}), {('calls', 'NextStep'): 1})
        self.assertEqual([n['name'] for n in self.graph['nodes']], ['Run', 'NextStep'])

    def test_invalid_nested(self):
        """Missing method terminators must not transfer calls to an earlier method."""
        text = 'Procedure A() A(); Procedure B() A(); EndProcedure'
        self.assertFalse(self.step({'x.bsl': text}))
        self.assertEqual(self.graph['metadata']['providers']['native-bsl']['errors'], 1)

    def test_query_comparisons(self):
        """Equality inside a condition must not rebind or overwrite a query."""
        text = '''Procedure Run(Query)
            Query.Text = "SELECT * FROM Catalog.MARKER";
            q = New Query;
            If q = Undefined Then Return; EndIf;
            If q.Text = "SELECT * FROM Catalog.MARKER" Then Return; EndIf;
            q.Text = "SELECT * FROM Catalog.Goods";
        EndProcedure'''
        self.assertEqual(self.step({'run.bsl': text}), {('reads', 'Catalog.Goods'): 1})
        self.no_marker()

    def test_query_sources(self):
        """Nested source lists, metadata categories and parenthesized tables retain boundaries."""
        source = '''ВЫБРАТЬ Т.Код, Т.Имя ИЗ (Справочник.Склад) Т,
                    КритерийОтбора.СвязанныеДокументы(&Объект) К,
                    (ВЫБРАТЬ * ИЗ Документ.Счет, РегистрСведений.Цены.СрезПоследних(&Дата, )) ВТ
                    ГДЕ Т.Код В (&А, Документ.MARKER)
                    УПОРЯДОЧИТЬ ПО Т.Код, Документ.MARKER'''
        self.assertEqual(self.step({'list.sdbl': source}),
                         {('reads', key): 1 for key in ('Справочник.Склад', 'Документ.Счет',
                                                         'РегистрСведений.Цены',
                                                         'КритерийОтбора.СвязанныеДокументы')})
        self.no_marker()

    def test_temp_lifetime(self):
        """A reused temporary table name binds only to its live generation."""
        text = '''ВЫБРАТЬ 1 ПОМЕСТИТЬ ВТ;
ВЫБРАТЬ * ИЗ ВТ;
УНИЧТОЖИТЬ ВТ;
ВЫБРАТЬ * ИЗ ВТ;
ВЫБРАТЬ 2 ПОМЕСТИТЬ ВТ;
ВЫБРАТЬ * ИЗ ВТ;'''
        self.assertEqual(self.step({'packet.1cq': text}), {('writes', 'ВТ'): 2, ('reads', 'ВТ'): 2})
        lines = {n['id']: n['line'] for n in self.graph['nodes']}
        self.assertEqual(sorted((e['line'], lines[e['target']]) for e in self.graph['links']
                                if e['relation'] == 'reads'), [(2, 1), (6, 5)])

    def test_embedded_assignment(self):
        """Only a current query value can publish data from its static text property."""
        text = '''Procedure Run()
            q.Text = "SELECT * FROM Document.MARKER";
            q = New Query;
            q.Text = "SELECT * FROM Catalog.Goods, Document.Invoice";
            q = Other;
            q.Text = "SELECT * FROM Catalog.MARKER";
            other.q.Text = "SELECT * FROM Catalog.MARKER";
            src = New Query("SELECT * FROM Catalog.MARKER" + Ext);
        EndProcedure'''
        self.assertEqual(self.step({'run.bsl': text}),
                         {('reads', 'Catalog.Goods'): 1, ('reads', 'Document.Invoice'): 1})
        self.no_marker()

    def test_sql(self):
        """Qualified MERGE sources, comma joins and materialized CTEs have distinct scopes."""
        ddl = 'CREATE TABLE app.a(id int); CREATE TABLE app.b(id int); CREATE TABLE tmp(id int);'
        text = '''MERGE INTO app.a USING app.b ON true WHEN MATCHED THEN UPDATE SET id=0;
            WITH tmp AS NOT MATERIALIZED (SELECT * FROM app.a)
            SELECT * FROM tmp, app.b WHERE 1 IN (1, 2);
            SELECT 1 FROM app.a, app.b ORDER BY app.a.id, tmp.id;'''
        self.assertEqual(self.step({'tables.sql': ddl, 'run.sql': text}),
                         {('reads', 'app.a'): 2, ('reads', 'app.b'): 3, ('writes', 'app.a'): 1})
        self.assertFalse(self.step({'tables.sql': None}))

    def test_abap(self):
        """Public static method chains expose each name, leaving private chains inaccessible."""
        cls = '''CLASS tools DEFINITION. PUBLIC SECTION. CLASS-METHODS: a, b.
        PRIVATE SECTION. CLASS-METHODS: c, d. ENDCLASS.
        CLASS tools IMPLEMENTATION. METHOD a. ENDMETHOD. METHOD b. ENDMETHOD.
        METHOD c. ENDMETHOD. METHOD d. ENDMETHOD. ENDCLASS.'''
        program = 'REPORT check. tools=>a( ). tools=>b( ). tools=>c( ). tools=>d( ).'
        self.assertEqual(self.step({'main.abap': program, 'tools.abap': cls}),
                         {('calls', 'a'): 1, ('calls', 'b'): 1})

    def test_graphql(self):
        """Optional commas do not change spreads or split fragment declarations."""
        doc = 'query, Get { me { ...,Info ... on User { id } } } fragment, Info, on User { name }'
        self.assertEqual(self.step({'user.gql': doc}), {('uses', 'Info'): 1})
        self.assertEqual([n['name'] for n in self.graph['nodes']], ['Get', 'Info'])


if __name__ == '__main__':
    business.BINARY = Path(sys.argv.pop(1)).resolve()
    unittest.main()
