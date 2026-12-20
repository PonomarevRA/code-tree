"""Small trusted sources shared by native tests and compiler checks."""

LATEX = {
    'paper.tex': r"""\documentclass{article}
\usepackage{words}
\begin{document}
\section{Outline}
\input{part}
See \ref{sec:proof} and \cite{Knuth84}. \greet{World}
\bibliographystyle{plain}
\bibliography{refs}
\end{document}
""",
    'part.tex': r"""\subsection{Proof}\label{sec:proof}
Proof text.
""",
    'words.sty': r"""\ProvidesPackage{words}
\newcommand{\greet}[1]{Hello, #1!}
""",
    'refs.bib': """@book{Knuth84,
  author={Donald E. Knuth}, title={The {TeX}book},
  year={1984}, publisher={Addison-Wesley}}
"""
}

ANT = {
    'build.xml': """<project name="example" default="package">
  <import file="build-base.xml"/>
  <target name="compile" depends="prepare"><echo>compiled</echo></target>
  <target name="package" depends="compile"><antcall target="verify"/></target>
  <target name="verify"><echo>verified</echo></target>
</project>
""",
    'build-base.xml': '<project name="base"><target name="prepare"><echo>prepared</echo></target></project>'
}

ANTLR = {
    'Words.g4': r"""lexer grammar Words;
fragment LETTER: [a-zA-Z];
ID: LETTER+;
WS: [ \t\r\n]+ -> skip;
""",
    'Lines.g4': """parser grammar Lines;
options { tokenVocab=Words; }
start: entry+ EOF;
entry: key=ID # Named;
"""
}

BISON = {
    'expr.y': """%token NUMBER
%start input
%%
input: expr ;
expr: NUMBER | expr '+' NUMBER { $$ = $1 + $3; } ;
%%
"""
}
