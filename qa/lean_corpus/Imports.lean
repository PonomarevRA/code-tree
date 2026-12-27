import Lean

/-- Ask the matching compiler to parse each module header, without executing imports. -/
def main (args : List String) : IO Unit := do
  let [root] := args | throw (IO.userError "expected source root")
  let stdin ← IO.getStdin
  repeat
    let line ← stdin.getLine
    if line.isEmpty then break
    let name := line.trimAsciiEnd.toString
    let data ← IO.FS.readFile (root ++ "/" ++ name)
    let header ← Lean.parseImports' data name
    let names := header.imports.toList.map (fun i => i.module.toString)
    IO.println (String.intercalate "\t" (name :: names))
