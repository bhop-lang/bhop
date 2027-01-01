import BunnyHopper

/-!
# BunnyHopper Differential Oracle Executable (`bhop_oracle`)

Reads one S-expression command per line from stdin and executes the **exact
Lean-proved** Core-O, Core-T, KernelTile, and KernelUniform checkers and
evaluators:
- `(core-o <stmt>...)` → runs `BunnyHopper.CoreO.checkBlock [] [] 0 stmts` and, if
  accepted, `BunnyHopper.CoreO.evalBlock 0 { slots := [], heap := [] } stmts`.
- `(projected <roots> <pool> <body> <observations>)` → proposed lexical loans,
  including named forwarding. See `formal/core-o-projected.md`.
- `(core-t <expected-ty|none> <expr>)` → runs `BunnyHopper.CoreT.checkExpr`.
- `(kernel-tile <rows> <cols> <transposed> <off> <str> <vr> <vc> <len>)` → runs
  `BunnyHopper.KernelTile.transferFitsU64` (and cross-checks `transferFitsSplit32`).
- `(kernel-uniform <stmt>...)` → runs `BunnyHopper.KernelUniform.checkProg`.

Zero external dependencies; zero translation drift from the Lean theorems.
-/

namespace BunnyHopperOracle

inductive SExpr where
  | atom (s : String)
  | list (xs : List SExpr)
  deriving Repr

/-- Tokenize an S-expression line into `(`, `)`, and whitespace-separated atoms. -/
def tokenize (s : String) : List String :=
  let rec go (cs : List Char) (cur : List Char) (acc : List String) : List String :=
    match cs with
    | [] =>
        let acc := if cur.isEmpty then acc else String.ofList cur.reverse :: acc
        acc.reverse
    | c :: rest =>
        if c == '(' || c == ')' then
          let acc := if cur.isEmpty then acc else String.ofList cur.reverse :: acc
          go rest [] (c.toString :: acc)
        else if c.isWhitespace then
          let acc := if cur.isEmpty then acc else String.ofList cur.reverse :: acc
          go rest [] acc
        else
          go rest (c :: cur) acc
  go s.toList [] []

/-- Recursive-descent S-expression parser with explicit fuel (total). -/
def parseSExprs (fuel : Nat) (toks : List String) : Option (SExpr × List String) :=
  match fuel with
  | 0 => none
  | fuel + 1 =>
      match toks with
      | [] => none
      | ")" :: _ => none
      | "(" :: rest =>
          let rec parseList (f : Nat) (ts : List String) (acc : List SExpr) :
              Option (List SExpr × List String) :=
            match f with
            | 0 => none
            | f + 1 =>
                match ts with
                | ")" :: r => some (acc.reverse, r)
                | [] => none
                | _ =>
                    match parseSExprs f ts with
                    | some (e, r) => parseList f r (e :: acc)
                    | none => none
          match parseList fuel rest [] with
          | some (xs, r) => some (.list xs, r)
          | none => none
      | tok :: rest => some (.atom tok, rest)

def parseLine (line : String) : Option SExpr :=
  let toks := tokenize line
  match parseSExprs (toks.length + 10) toks with
  | some (e, []) => some e
  | _ => none

def parseBool : SExpr → Option Bool
  | .atom "true" => some true
  | .atom "false" => some false
  | _ => none

def parseNat : SExpr → Option Nat
  | .atom s => s.toNat?
  | _ => none

def parseInt : SExpr → Option Int
  | .atom s => s.toInt?
  | _ => none

def parseUInt64 : SExpr → Option UInt64
  | .atom s =>
      match s.toNat? with
      | some n => if n < BunnyHopper.KernelTile.u64Mod then some (UInt64.ofNat n) else none
      | none => none
  | _ => none

/-! ### Core-O S-expression decoder -/

partial def parseOTy : SExpr → Option BunnyHopper.CoreO.OTy
  | .atom "int" => some .int
  | .atom "bool" => some .bool
  | .list [.atom "box", t] => do return .box (← parseOTy t)
  | .list [.atom "opt", t] => do return .opt (← parseOTy t)
  | .list [.atom "pair", a, b] => do return .pair (← parseOTy a) (← parseOTy b)
  | .list [.atom "ref", m, t] => do return .ref (← parseBool m) (← parseOTy t)
  | _ => none

def parseRVal : SExpr → Option BunnyHopper.CoreO.RVal
  | .list [.atom "int", n] => do return .intLit (← parseInt n)
  | .list [.atom "bool", b] => do return .boolLit (← parseBool b)
  | .list [.atom "copy", x] => do return .copyVar (← parseNat x)
  | .list [.atom "move", x] => do return .moveVar (← parseNat x)
  | .list [.atom "box-new", x] => do return .boxNew (← parseNat x)
  | .list [.atom "read-deref", r] => do return .readDeref (← parseNat r)
  | .list [.atom "borrow", m, x] => do return .borrow (← parseBool m) (← parseNat x)
  | .list [.atom "reborrow", m, r] => do return .reborrow (← parseBool m) (← parseNat r)
  | .list [.atom "call-scoped", m, recv] => do return .callScoped (← parseBool m) (← parseNat recv)
  | .list [.atom "none", t] => do return .noneOpt (← parseOTy t)
  | .list [.atom "some", x] => do return .someVar (← parseNat x)
  | _ => none

partial def parseStmt : SExpr → Option BunnyHopper.CoreO.Stmt
  | .list [.atom "let", x, m, t, r] => do
      return .letBind (← parseNat x) (← parseBool m) (← parseOTy t) (← parseRVal r)
  | .list [.atom "assign", x, r] => do
      return .assign (← parseNat x) (← parseRVal r)
  | .list [.atom "write-deref", r, n] => do
      return .writeDeref (← parseNat r) (← parseInt n)
  | .list [.atom "call-excl", x1, m1, x2, m2] => do
      return .callExcl (← parseNat x1) (← parseBool m1) (← parseNat x2) (← parseBool m2)
  | .list (.atom "block" :: ss) => do
      let body ← ss.mapM parseStmt
      return .block body
  | .list (.atom "if-let" :: v :: m :: recv :: ss) => do
      let body ← ss.mapM parseStmt
      return .ifLetScoped (← parseNat v) (← parseBool m) (← parseNat recv) body
  | _ => none

def formatVal : BunnyHopper.CoreO.Val → Option String
  | .int n => some (toString n)
  | .bool b => some (if b then "true" else "false")
  | .optNone => some "null"
  | .optSome v => formatVal v
  | _ => none

def formatStoreSummary (σ : BunnyHopper.CoreO.Store) : String :=
  let slotParts := σ.slots.reverse.filterMap fun (x, s) =>
    if s.depth == 0 then
      match s.val with
      | some v =>
          match formatVal v with
          | some vs => some s!"v{x}={vs}"
          | none => none
      | none => none
    else none
  let maxDrop := σ.heap.foldl (fun acc c => max acc c.drops) 0
  let header := s!"OK maxdrop={maxDrop}"
  if slotParts.isEmpty then header
  else header ++ " " ++ String.intercalate " " slotParts

/-! ### Core-T S-expression decoder -/

def parsePrim : String → Option BunnyHopper.CoreT.Prim
  | "i8" => some .i8 | "i16" => some .i16 | "i32" => some .i32 | "i64" => some .i64
  | "u8" => some .u8 | "u16" => some .u16 | "u32" => some .u32 | "u64" => some .u64
  | "f32" => some .f32 | "f64" => some .f64
  | "bool" => some .bool | "char" => some .char | "str" => some .str
  | "void" => some .void | "never" => some .never
  | _ => none

partial def parseTTy : SExpr → Option BunnyHopper.CoreT.Ty
  | .atom s => do return .prim (← parsePrim s)
  | .list [.atom "opt", t] => do return .opt (← parseTTy t)
  | .list [.atom "err", ok, err] => do return .errUnion (← parseTTy ok) (← parseTTy err)
  | .list [.atom "pair", a, b] => do return .pair (← parseTTy a) (← parseTTy b)
  | .list [.atom "array", n, t] => do return .array (← parseNat n) (← parseTTy t)
  | .list [.atom "list", t] => do return .list (← parseTTy t)
  | .list [.atom "slice", m, t] => do return .slice (← parseBool m) (← parseTTy t)
  | .list [.atom "borrow", m, t] => do return .borrow (← parseBool m) (← parseTTy t)
  | _ => none

partial def parseOptTTy : SExpr → Option (Option BunnyHopper.CoreT.Ty)
  | .atom "none" => some none
  | e => do return some (← parseTTy e)

partial def parseTExpr : SExpr → Option BunnyHopper.CoreT.Expr
  | .atom "null" => some .nullLit
  | .list [.atom "var", x] => do return .var (← parseNat x)
  | .list [.atom "int", n] => do return .lit .int (← parseInt n)
  | .list [.atom "float", n] => do return .lit .float (← parseInt n)
  | .list [.atom "bool", b] => do return .boolLit (← parseBool b)
  | .list [.atom "let", x, ann, rhs, body] => do
      return .letIn (← parseNat x) (← parseOptTTy ann) (← parseTExpr rhs) (← parseTExpr body)
  | .list [.atom "if", c, t, e] => do
      return .ifExpr (← parseTExpr c) (← parseTExpr t) (← parseTExpr e)
  | .list [.atom "coalesce", l, r] => do
      return .coalesce (← parseTExpr l) (← parseTExpr r)
  | .list [.atom "unwrap-opt", e] => do
      return .unwrapOpt (← parseTExpr e)
  | .list [.atom "pair", a, b] => do
      return .pair (← parseTExpr a) (← parseTExpr b)
  | _ => none

partial def formatTTy : BunnyHopper.CoreT.Ty → String
  | .prim p => (reprStr p).replace "BunnyHopper.CoreT.Prim." ""
  | .opt t => s!"?{formatTTy t}"
  | .errUnion ok err => s!"({formatTTy ok} ! {formatTTy err})"
  | .pair a b => s!"({formatTTy a}, {formatTTy b})"
  | .array n t => s!"[{n}]{formatTTy t}"
  | .list t => s!"List[{formatTTy t}]"
  | .slice false t => s!"[]{formatTTy t}"
  | .slice true t => s!"[]mut {formatTTy t}"
  | .borrow false t => s!"&{formatTTy t}"
  | .borrow true t => s!"&mut {formatTTy t}"
  | .named id _ => s!"Named{id}"
  | .param id => s!"T{id}"
  | .dynIface id => s!"dyn I{id}"
  | .fnTy false _ _ => "fn"
  | .fnTy true _ _ => "shared fn"

/-! ### Kernel Uniformity S-expression decoder -/

private def freshSite : StateT Nat Option Nat := do
  let site ← get
  set (site + 1)
  return site

partial def parseKExpr : SExpr → StateT Nat Option BunnyHopper.KernelUniform.KExpr
  | .atom "wg-id" => pure .wgId
  | .atom "sg-idx" => pure .sgIdx
  | .atom "sg-lane" => pure .sgLane
  | .atom "local-idx" => pure .localIdx
  | .list [.atom "const", n] => do return .constInt (← liftM (parseInt n))
  | .list [.atom "var", x] => do return .var (← liftM (parseNat x))
  | .list [.atom "slice-read", idx] => do return .sliceRead (← parseKExpr idx)
  | .list [.atom "bcast", val, src] => do return .bcast (← freshSite) (← parseKExpr val) (← parseKExpr src)
  | .list [.atom "add", a, b] => do return .add (← parseKExpr a) (← parseKExpr b)
  | .list [.atom "eq", a, b] => do return .eq (← parseKExpr a) (← parseKExpr b)
  | _ => failure

partial def parseKStmt : SExpr → StateT Nat Option BunnyHopper.KernelUniform.KStmt
  | .atom "wg-barrier" => do return .wgBarrier (← freshSite)
  | .list [.atom "assign", x, e] => do
      return .assign (← liftM (parseNat x)) (← parseKExpr e)
  | .list [.atom "slice-write", idx, e] => do
      return .sliceWrite (← parseKExpr idx) (← parseKExpr e)
  | .list [.atom "tile-fill-store", val, off] => do
      return .tileFillStore (← freshSite) (← parseKExpr val) (← parseKExpr off)
  | .list [.atom "if", cond, .list thn, .list els] => do
      return .ifStmt (← parseKExpr cond) (← thn.mapM parseKStmt) (← els.mapM parseKStmt)
  | _ => failure

/-! ### Command dispatch -/

def emptyConforms : BunnyHopper.CoreT.Conforms :=
  { holds := fun _ _ => false
    subst_preserves := fun _ _ _ h => by cases h }

/-- Source interpretation of the end-to-end specialization fixture. -/
private def kernelCallProbe (wrapped : Bool) (x cap : Int32) : Option Int32 :=
  let leaf : BunnyHopper.KernelSpecialize.Expr := .plus .arg (.lit 1)
  let chain : BunnyHopper.KernelSpecialize.Expr := .call .poly .arg (.call .poly .arg leaf)
  let callback : BunnyHopper.KernelSpecialize.Expr := .ifZero .arg (.plus .capture .capture) (.plus .arg .capture)
  let f := fun v => BunnyHopper.KernelSpecialize.eval (fun _ => none) .wrap v cap callback
  if wrapped then BunnyHopper.KernelSpecialize.eval f .wrap x cap (.call .kernel chain (.apply .arg))
  else BunnyHopper.KernelSpecialize.eval f .checked x cap chain

/-! ### Proposed projected Core-O (separate from the whole-slot oracle) -/
namespace ProjectedOracle
open BunnyHopper.CoreO BunnyHopper.CoreO.Projected

private def mode : SExpr → Option Bool
  | .atom "mut" => some true
  | .atom "ro" => some false
  | _ => none

private def projection : SExpr → Option Projection
  | .list [.atom "field", i] => do return .field (← parseNat i)
  | .list [.atom "element", i] => do return .element (← parseNat i)
  | .atom "box" => some .box
  | .atom "shared" => some .shared
  | .atom "unwrap" => some .unwrap
  | _ => none

private def place : SExpr → Option Place
  | .list (x :: ps) => do return ⟨← parseNat x, ← ps.mapM projection⟩
  | _ => none

private def field : SExpr → Option Field
  | .list [m, p] => do return ⟨← place p, ← mode m⟩
  | _ => none

-- A payload can only refer to earlier allocations. Do not silently use the
-- total ghost pool's default value for a missing handle.
private partial def obj (limit : Nat) : SExpr → Option Obj
  | .atom n => n.toInt?.map Obj.scalar
  | .list [.atom "handle", i] => do
    let a ← parseNat i
    guard (a < limit)
    return .handle a
  | .list [.atom "box", v] => do return .node .box [← obj limit v]
  | .list [.atom "some", v] => do return .node .optional [← obj limit v]
  | .list [.atom "none"] => some (.node .optional [])
  | .list (.atom "fields" :: vs) => do return .node .fields (← vs.mapM (obj limit))
  | .list (.atom "buffer" :: vs) => do return .node .buffer (← vs.mapM (obj limit))
  | _ => none

private def root (limit : Nat) : SExpr → Option (Bool × Obj)
  | .list [m, v] => do return (← mode m, ← obj limit v)
  | _ => none

private partial def block (limit : Nat) : SExpr → Option Block
  | .list (.atom "seq" :: bs) => do
    return (← bs.mapM (block limit)).foldr Block.seq .done
  | .list [.atom "scope", .list fs, b] => do return .scope (← fs.mapM field) (← block limit b)
  | .list [.atom "reborrow", i, m, b] => do return .reborrow (← parseNat i) (← mode m) (← block limit b)
  | .list [.atom "read", i] => do return .read (← parseNat i)
  | .list [.atom "write", i, n] => do return .write (← parseNat i) (.scalar (← parseInt n))
  | .list [.atom "set", p, v] => do return .replace (← place p) (← obj limit v)
  | _ => none

private def named : SExpr → Option (Nat × Field)
  | .list [x, f] => do return (← parseNat x, ← field f)
  | _ => none

private def arg : SExpr → Option Forwarding.Arg
  | .list [.atom "receiver", x] => do return .receiver (← parseNat x)
  | .list (.atom "scoped" :: xs) => do return .scoped (← xs.mapM parseNat)
  | .atom "ordinary" => some .ordinary
  | _ => none

private def resultField : SExpr → Option Forwarding.Return
  | .list (x :: y :: m :: ps) => do return ⟨← parseNat x, ← parseNat y, ← ps.mapM projection, ← mode m⟩
  | _ => none

private def namedBody : Block → Option Forwarding.Body
  | .done => some .done
  | .seq a b => do return .seq (← namedBody a) (← namedBody b)
  | .read x => some (.read x)
  | .write x v => some (.write x v)
  | .replace p v => some (.replace p v)
  | _ => none

-- Outer none denotes malformed input; inner none denotes static rejection.
private def evaluate (limit : Nat) (wr : Nat → Bool) (H : Pool) (v : Obj) : SExpr → Option (Option Result)
  | .list [.atom "forward", .list inputs, .list args, .list fields, src] => do
    let xs ← inputs.mapM named
    let actuals ← args.mapM arg
    let returns ← fields.mapM resultField
    let body ← namedBody (← block limit src)
    -- capture pushes onto the head; reverse once to keep names parallel.
    let fs := (xs.map Prod.snd).reverse
    let some loans := capture wr 1 [] fs | return none
    let some code := Forwarding.compile wr (xs.map Prod.fst) loans actuals returns body | return none
    if !fs.all (fun f => (get H v (route f.place)).isSome) then return some .trap
    return some (run H v [] code)
  | src => do
    let b ← block limit src
    if !check wr 0 [] [] b then return none
    return some (run H v [] b)

private def observe (H : Pool) (v : Obj) (p : Place) : Option String := do
  let .scalar n ← get H v (route p) | none
  return toString n

def query (roots pool : List SExpr) (src : SExpr) (obs : List SExpr) : Option String := do
  let heap ← pool.zipIdx.mapM fun (v, i) => obj i v
  let vars ← roots.mapM (root heap.length)
  let observations ← obs.mapM place
  let H : Pool := fun a => heap[a]?.getD (.scalar 0)
  let wr := fun i : Nat => (vars[i]?.map Prod.fst).getD false
  let v := Obj.node .fields (vars.map Prod.snd)
  match ← evaluate heap.length wr H v src with
  | none => return "REJECT"
  | some .stuck => return "STUCK"
  | some .trap => return "TRAP"
  | some (.ok final) =>
    let some values := observations.mapM (observe H final) | return "BAD_OBSERVATION"
    return String.intercalate " " ("OK" :: values)

end ProjectedOracle

def handleLine (line : String) : String :=
  if (tokenize line).isEmpty then ""
  else
    match parseLine line with
    | none => "PARSE_ERROR"
    | some (.list [.atom "projected", .list roots, .list pool, src, .list obs]) =>
        (ProjectedOracle.query roots pool src obs).getD "PARSE_ERROR"
    | some (.list (.atom "core-o" :: ss)) =>
        match ss.mapM parseStmt with
        | none => "PARSE_ERROR"
        | some stmts =>
            match BunnyHopper.CoreO.checkBlock [] [] 0 stmts with
            | none => "REJECT"
            | some _ =>
                match BunnyHopper.CoreO.evalBlock 0 { slots := [], heap := [] } stmts with
                | .stuck => "STUCK"
                | .ok σ' => formatStoreSummary σ'
    | some (.list [.atom "core-t", expS, exprS]) =>
        match parseOptTTy expS, parseTExpr exprS with
        | some expTy, some expr =>
            match BunnyHopper.CoreT.checkExpr emptyConforms (fun _ => none) (fun _ => none) none expr expTy with
            | none => "REJECT"
            | some (_, t) => s!"ACCEPT {formatTTy t}"
        | _, _ => "PARSE_ERROR"
    | some (.list [.atom "kernel-lane", n]) =>
        match parseNat n with
        | some v =>
          let ops : List BunnyHopper.KernelWorkgroup.Op :=
            [.sum, .minimum, .maximum, .broadcast 4294967295, .count, .prefixCount, .barrier]
          String.intercalate " " (ops.flatMap fun op =>
            (BunnyHopper.KernelWorkgroup.device [v.toUInt32] op).map toString)
        | none => "PARSE_ERROR"
    | some (.list [.atom "kernel-call", mode, x, cap]) =>
        match parseBool mode, parseInt x, parseInt cap with
        | some wrapped, some v, some k =>
            match kernelCallProbe wrapped v.toInt32 k.toInt32 with
            | some result => toString result
            | none => "integer-overflow"
        | _, _, _ => "PARSE_ERROR"
    | some (.list [.atom "kernel-tile", rS, cS, trS, offS, strS, vrS, vcS, lenS]) =>
        match parseNat rS, parseNat cS, parseBool trS, parseUInt64 offS,
              parseUInt64 strS, parseUInt64 vrS, parseUInt64 vcS, parseUInt64 lenS with
        | some rows, some cols, some transposed, some offset,
          some stride, some validRows, some validCols, some sliceLen =>
            let t : BunnyHopper.KernelTile.TileTransfer :=
              { rows, cols, transposed, offset, stride, validRows, validCols, sliceLen }
            let u64Ok := BunnyHopper.KernelTile.transferFitsU64 t
            let splitOk := BunnyHopper.KernelTile.transferFitsSplit32 t
            if BunnyHopper.KernelTile.activeRows t ≤ BunnyHopper.KernelTile.u32Mod && u64Ok != splitOk then
              "INTERNAL_ERROR"
            else if u64Ok then "OK" else "TRAP"
        | _, _, _, _, _, _, _, _ => "PARSE_ERROR"
    | some (.list (.atom "kernel-uniform" :: ss)) =>
        match ((ss.mapM parseKStmt).run' 0) with
        | none => "PARSE_ERROR"
        | some stmts =>
            if BunnyHopper.KernelUniform.checkProg stmts then "OK" else "REJECT"
    | some _ => "PARSE_ERROR"

end BunnyHopperOracle

def main : IO Unit := do
  let stdin ← IO.getStdin
  let stdout ← IO.getStdout
  repeat do
    let line ← stdin.getLine
    if line.isEmpty then break
    let out := BunnyHopperOracle.handleLine line
    if !out.isEmpty then
      stdout.putStrLn out
      stdout.flush
