# attr3_publish_write_scan.ps1 -- REGRESSION TRIPWIRE for the emitted PLAYBACK-ATTR-3-CUDA job
# templates. It is NOT a soundness proof, and nothing may rely on it as one.
#
# THE SAFETY BOUNDARY IS AT RUNTIME, in tools/profiling/bachelor/AttrCudaArtifacts.psm1 and
# tools/profiling/bachelor/AttrCudaOwnerFootage.psm1: every publish write goes through
# Publish-AttrCuda* / New-AttrCudaDirectory (slot check + write in one call), every tree delete
# through Remove-AttrCudaTree (trusted-root ancestor chain + no reparse point inside). The job's
# trusted roots (the agent root, C:\mlvtmp) are provisioning boundaries.
#
# WHAT THIS SCRIPT DOES: it rejects the known-dangerous SHAPES a trusted author could introduce by
# accident into the three templates, using an allowlist so that an unfamiliar shape fails loudly
# and gets reviewed instead of passing silently:
#   R1 commands      only allowlisted cmdlets, template-defined functions and module-defined
#                    functions, exact case (raw Set-Content/Copy-Item/Move-Item/Remove-Item/Out-File,
#                    Add-Type, New-Object, Set-Variable, Invoke-Expression, ... are not allowlisted).
#   R2 arguments     New-Item (-Path; -ItemType literally Directory|File; no -Name), Expand-Archive
#                    (-DestinationPath), Export-Csv (-LiteralPath) and Start-Process (each -Redirect*)
#                    name a destination provable under $Work; no positional use; no splatting;
#                    ForEach-Object takes script blocks only; the -TrustedRoot of Remove-AttrCudaTree,
#                    Remove-AttrCudaPartialFile, Remove-AttrCudaInputFileByContent and
#                    New-AttrCudaOwnedRoot is literally $AgentRoot or 'C:\mlvtmp'.
#   R3 dynamic calls `&` only on a literal ending in .exe or an allowlisted child-executable variable;
#                    no dot-sourcing.
#   R4 .NET          allowlisted static members and instance method names only.
#   R5 assignments   plain or index assignments; $script: only for non-root names; $env:TEMP/TMP only
#                    to provable values; $Work assigned exactly once, at top level, canonically.
#   R6 redirections  $null or provable.
#   R7 provable      $Work; Join-Path <provable> <safe literal child>; a variable whose every
#                    assignment is a plain '=' of a provable expression.
#   R8 directives    no `using` statements and no `#requires` in a template.
#
# SPLICED HELPER BODIES (ATTR3-SCANNER-HARDEN-1, CoS Prevention note on #432). A generator also
# splices module helpers into the emitted job (Get-AttrCudaEmbeddedFunctionSource -Name @(...)). The
# template scan sees such a helper by NAME only (it is a known command), so a raw write into $Pub
# inside its body used to pass. With -SpliceSource <files> the scan enumerates every
# Get-AttrCudaEmbeddedFunctionSource call site in those files (every literal -Name; a name list that
# is not literal is a 'splice' finding, never a silent skip), reads each body with the extractor's own
# regex, and runs R1 R2 R3 R4 R5 R6 R8 over it exactly as over a template, minus the "$Work assigned once
# at top level" half of R5 (a function body is not a job). Findings are reported separately as
# splicedViolations with the function, its module line and the offending token; the template verdict in
# `violations` is unchanged.
#
# MODULE BINDING (ATTR3-SCAN-COVERAGE-LIMITS-1 L2). A call is resolved against the module the extractor
# will read for THAT call, not against every -ModulePath module:
#   - no -ModulePath on the call, or an empty / blank / $null one (the extractor falls back to its default):
#     the -ModulePath module that defines the extractor itself; when no -ModulePath module defines it,
#     every -ModulePath module is a candidate;
#   - a rooted string literal, or exactly `Join-Path $PSScriptRoot '<child>'` (resolved against the
#     directory of the file that holds the call): the -ModulePath module with that FULL path, never one
#     with the same file name elsewhere; no such module is a 'splice' finding;
#   - any other -ModulePath expression (a variable, an index, a sub-expression, however path-like its
#     text): every -ModulePath module is a candidate, so the name must be defined by exactly one of them;
#   - a call that splats, or passes a second positional argument (which binds -ModulePath), or repeats
#     -ModulePath, or gives a relative literal path: a 'splice' finding, because its module is unknown.
# The extractor's parameters are read only by their exact names or declared aliases (-Name, -ModulePath, the common
# parameters and -vb / -db / -ea ...); an abbreviation (-M, -Na) binds by prefix against a parameter set this scan does not
# prove, so it is an unproven binding (r9, below). A -Name that is anything but string constants in @( ) / , / parentheses
# (a + expression, a variable) is a 'splice' finding. Template parameters of New-Item, Expand-Archive, Export-Csv and Start-Process are
# likewise matched by prefix and by the cmdlet's own aliases (-RSO, -RSE, -LP).
# A name the bound module does not define, a name two candidates define, or a module the scan was not
# given is a 'splice' finding (fail closed): the scan never reads a same-named helper from a module the
# extractor will not read. A variable -ModulePath is bound only by uniqueness; the text of the temp file
# a job passes there is not read (a declared limit, left OPEN on ATTR3-SCAN-DYNAMIC-PATH-LITERAL-BIND-1).
#
# UNPROVEN BINDING (r9 hub ruling, the CLASS rule; opus r8 B1/B2, sol r8 L2). Eight rounds each closed one construct that
# changes WHICH module or object a name binds to at run time, and the next key found another of the same class. The rule is
# the class, not the instance: when the scan cannot prove a binding statically it reports an 'unproven-binding' finding
# (token 'unproven-binding'; rule 'splice' on a call or module, rule 'unproven-binding' in a template or body) and fails
# closed, instead of scanning the module or trusting the object it would merely assume. Every binding failure of a call above
# carries that token. The routes, one shared model (Get-VariableRouteBinding):
#   1. $PSDefaultParameterValues: ANY reference to it in a splice source, a -ModulePath module (its top-level code runs in the
#      generator's session), a template or a body -- an assignment, an index or member set, .Add(), a second variable holding
#      it, Set-Variable / the variable: drive / Get-Variable naming it (a wildcard or a name built from constants included), a
#      string that names it -- because a default it holds binds a parameter the command does not name
#      ('Get-AttrCudaEmbeddedFunctionSource:ModulePath', '*:ModulePath', 'Join-Path:AdditionalChildPath', 'New-Item:Name').
#   2. A variable bound by Set- / New- / Remove- / Clear- / Get-Variable (and sv, set, nv, rv, clv, gv; a name the scan cannot
#      read, a wildcard that matches, or no name at all), the variable: drive, a variable parameter by any prefix the command's
#      OWN parameter set accepts (Tee-Object -Va, Invoke-WebRequest -Ses), or the session-state API ($ExecutionContext,
#      .SessionState, .SessionStateProxy, .PSVariable, [psvariable]): for $PSScriptRoot (an extractor input) the call is
#      unproven; for an R5 receiver the origin gains 'unproven-binding' (never inert) and a separate finding names the route.
#   3. An extractor call that abbreviates a parameter or splats.
#   4. (r10, sol r9; key attack catalogue row S-06: "a literal source-defined variable-cmdlet alias -> follow its binding or report
#      unproven-binding".) Before any rule reads a command by name, the aliases the scanned file defines -- Set-Alias / New-Alias /
#      sal / nal, the alias: drive (New-Item, Set-Item, ${alias:x} = ...), a rename, copy or move on alias: or function: -- and, for a
#      splice source, the ones the -ModulePath modules' top-level code defines, are resolved, chains followed (Get-AliasContext), and
#      routes 2 and 1 and the shadow rule run on every name a command resolves to, so `Set-Alias Rebind Set-Variable; Rebind
#      PSScriptRoot ...` is judged as Set-Variable. An alias whose NAME is not a literal makes every command also read as its target.
#      An alias the scan cannot resolve (a target that is not a literal or that no command answers to, a splatted alias command,
#      Import-Alias, an alias: drive use or path it does not model, a rename fed a source it cannot read in a file that uses the alias:
#      drive, a function: drive body that is not a script block) makes every variable binding in the file unproven.
#   5. (r11, Dot B11, r10 adversary A1/A2.) A member name built only from literals (.('GetVariableValue'), .('Session'+'State'),
#      .$('PS'+'Variable')) is folded and judged as the literal name in route 2 (.InvokeCommand included), and a name built from
#      literals that folds to PSDefaultParameterValues is a route 1 reference. A member name the scan cannot fold, on a receiver
#      that may be the session ($PSCmdlet, $ExecutionContext, $Host, $MyInvocation, a variable bound from one, a type, a command
#      result; $_ / $input / $args in a tree that names one), makes every binding it could reach unproven. An alias a -ModulePath
#      module defines for a command the scan evaluates (Join-Path, Split-Path, New-Object, the extractor) makes every call in the
#      importing source unproven. OPEN (successor ATTR3-SCAN-IMPORT-FOLLOW-1): the aliases of a module a source imports from
#      OUTSIDE -ModulePath, or by a path the scan cannot read, are not followed.
#
# ENGINE-VALUE CONTAINMENT (ATTR3-SCAN-UNBOUNDED-SOUNDNESS-1; one class rule: it never accepts a call, module or body the base refused, but a
# call it makes unproven is no longer spliced, so the findings of the body that call would have bound are not listed). Routes 1-5 decided
# whether an engine value (a module, a command, a script block, session state) reaches a receiver from a fixed carrier list, a flow test
# that defaulted to "does not flow" and plain '=' chains. Now every ORIGIN of an engine value in a binding scope (a splice source, a
# -ModulePath module, a template, a body) must be CONTAINED, or it is an ESCAPE:
#   E1 origins (read through the file's aliases and Import-Module -Prefix values): a session root ($PSCmdlet, $ExecutionContext, $Host,
#      $MyInvocation, $this), a carrier command (Get-Variable, Get-Module, Import-Module -PassThru, New-Module, Get-Command, Get-Host,
#      Get-Runspace, Get-PSCallStack), an item or content command (Get-Item, Get-ChildItem, Get-Content, Get-ItemProperty,
#      Get-ItemPropertyValue and their aliases) whose operand reduces (constants plus single-assignment propagation) to a function:,
#      alias: or variable: path or is built only from literals that can spell one, ${function:X} / $function:X / ${alias:X} reads,
#      and a .Module or .ScriptBlock member.
#   E2 containment: S1 tested in place and bound nowhere (an if / elseif / while / until condition, -not or !, a [bool] or [void]
#      cast, `$null -eq <value>` with $null on the LEFT -- `<collection> -ne $null` filters and hands the elements on --, piped to
#      the stock Out-Null (no function or alias of that name in the tree or a module), assigned to $null by a STATEMENT -- an
#      assignment used as a value hands it on) with no variable parameter and no splat on the command; S2 ${function:X}
#      in a .ps1 that defines X, flowing only into arguments of functions that file defines; S3 a plain '=' to a variable nothing else
#      binds, whose every read is a constant member chain of data members (Definition, ParameterSetName, Source), an S1 test or the
#      command element of an S4 call; S4 `& V { <literal> } <args>` where the literal is MODULE-INERT (no scoped assignment, data
#      section, function or alias definition, variable route, function: / alias: route, computed command name, runtime code or
#      unfoldable member) and no -ModulePath module function assigns or routes AttrCudaModulePath. Anything else -- a command or
#      function argument, an array or hashtable element, a foreach source, a multi-target assignment, a pipeline into anything but
#      Out-Null, a function or block output, a variable parameter, & or . on the origin itself -- is an ESCAPE.
#   E3 an escape anywhere in a tree is a route (Get-VariableRouteBinding, checked after the routes above keep their reasons): every
#      extractor call in a splice source becomes unproven-binding, a module gets the per-module finding, an R5 receiver gains the
#      unproven-binding origin.
#   E4 runtime code fails closed without an origin: Invoke-Expression / iex (also as `& $c` where $c reduces to its name),
#      Invoke-Command / icm / Start-Job / Start-ThreadJob whose -ScriptBlock (bound as the cmdlet binds it) is not a literal, or with
#      -FilePath, or arguments the scan cannot bind, [scriptblock]::Create (and ::Create on a type held in a variable), a conversion
#      of anything but a literal to [scriptblock] or an -as to it, .InvokeScript, .NewScriptBlock,
#      .Invoke, .InvokeReturnAsIs, .NewBoundScriptBlock (0 real uses, so unconditional), and .InvokeMember / .GetProperty /
#      .GetMethod / .GetField by a name the scan cannot fold on a receiver that may be the session (or by a session member's name).
#   E5 [Alias('n')] on a function's param block (the file's or a -ModulePath module's) is an alias definition n -> that function, and
#      every command name is also read through the Import-Module -Prefix values of the file and the modules (a splatted or
#      non-constant -Prefix makes every binding in the file unproven).
#   Residuals, named: engine TYPE expressions ([runspace], [powershell], RunspaceFactory, ...) are not E2 origins -- they build NEW
#   runspaces in AttrCudaArtifacts.psm1 (:6745-6750, :7661-7666) and keep routes 2-5 only (card ATTR3-ENGINE-TYPE-CONTAINMENT-1); an
#   index into .PSObject.Properties / .Methods / .Members the scan cannot fold is not yet judged by the receiver test (card
#   ATTR3-PSOBJECT-INDEX-CARRIER-TREE-1: it would fail closed on AttrCudaArtifacts.psm1:462, :2916, :2946, :4927, a carrier tree through
#   its [scriptblock] parameters); and an item command's path built at run time (a parameter, a command result) with no literal
#   fragment of a drive name is a run-time-built path this scan cannot read, a declared limit; so is compiled code (Add-Type), which
#   this scan never reads. The -ModulePath modules are parsed and their aliases read before any template is scanned, and every
#   per-variable proof (reduction, S3) is a per-tree index or memo, so a source's cost stays linear in its size.
#
# PROPERTY SETS IN BODIES (ATTR3-SCAN-COVERAGE-LIMITS-1 L1). `$receiver.Member = ...` is an R5 finding
# (token = the target text), and in a spliced body each one carries an `origin` for the receiver:
# 'literal' / 'constructed:<Type>' when EVERY assignment to the receiver variable builds a fresh object
# (a hashtable, [ordered] or [pscustomobject] literal; New-Object <Type>; [Type]::new) and nothing else
# binds the variable. Otherwise it lists, ';'-joined: 'other' (a command or member result, a compound
# assignment, a foreach variable, a multi-target assignment, [ref]$v, -OutVariable / -ErrorVariable /
# ... or their aliases and prefixes), 'unbound' (a parameter, or no binding at all), 'undominated' (a
# fresh assignment exists but does not come first in a block that encloses the property set, or lies
# across a function boundary), 'automatic' (the engine binds the name: $_, $PSItem, $args, ...), and for
# a different receiver shape 'nested' (`$a.b.c = ...`), 'scoped' or 'complex'. Casts other than
# [ordered] / [pscustomobject] / [hashtable] around a literal build an instance of that type: 'other'.
# An assignment through another scope (`$script:r = ...`) is not a binding of this body's `$r`: 'other'.
# A setter inside a `trap` body, or inside a script block that is not an argument of a command, is not "after
# the assignment, in line": 'undominated'.
#
# SHADOWED COMMANDS (third adversary pass, A5/A6/A7). The scan evaluates Join-Path (a provable destination, a
# bound module), Split-Path and New-Object by their stock behaviour. A template or body that defines a function
# or Set-Alias / New-Alias with one of those names (or an allowlisted cmdlet's name) is an R1 finding, and a
# splice source that does so (or shadows the extractor itself) is a 'splice' finding, because the scan's own
# evaluation then says nothing about what the script runs. The alias's name is read from every spelling of -Name
# (positional, separated, colon form `-Name:Join-Path`, any unique prefix); a name that is not a string constant
# is a finding of its own kind, and so is a path or variable on the alias: / function: drives that names, or
# could name, such a command (`Set-Item alias:Join-Path`, `${function:Join-Path} = ...`). A rename, move or copy
# operand written as ('Join-Path'), $('Join-Path'), [string]'Join-Path' or 'Join-' + 'Path' is read as the constant
# it is; on those commands an operand the scan cannot reduce to a constant, next to a function: / alias: route or an
# evaluated name, is a finding of its own kind ('computed-rename'); so is an operand built only from literals that
# the scan cannot reduce (`('Join', 'Path') -join '-'`), whatever sits beside it, because the source text fixes its
# value; a cast over an array-valued operand (`[string]@('fun', 'ction:Join-Path')`) is never split and fails closed (OFS-dependent),
# on an item command (Set-Item, New-Item, ...) as on a rename. r7: a constant reads $true / $false as 'True' / 'False' after a string,
# and a '+' whose left is not a string (`1 + 2`, `$true + 'x'`) has no string value; an assignment target is stripped of EVERY
# type conversion and attribute (`[object][string]$x = ...`, `[ValidateNotNull()][string]$x = ...`) by Get-AssignmentTarget.
# An operand holding a variable or a command is a run-time-built value and stays a declared limit. Left OPEN: a drive
# path built at run time (`'al' + 'ias:'`), Import-Alias, and a relative path after `Set-Location alias:`.
#
# $PSScriptRoot (r4, adversary r3 A2). `Join-Path $PSScriptRoot '<child>'` is read as the directory of the file that
# holds the call only while the file never rebinds $PSScriptRoot: an assignment (any scope qualifier, typed or compound),
# a multi-target assignment, a foreach variable, [ref], a parameter, -OutVariable and its relatives, Set-Variable /
# New-Variable / Remove-Variable / Clear-Variable (a name the scan cannot read counts), or the variable: drive makes the
# binding a 'splice' finding naming that reason. Parameter and variable names are compared without their scope
# qualifier (`param([T]$local:r)` binds $r).
#
# Provider paths and data sections (r5, Dot B5-B8). Every comparison of an alias: / function: / variable: tail reads it through
# Get-ProviderLeaf, which drops leading whitespace, './', '.\' and doubled separators and scope qualifiers, so
# `function:./Join-Path` and `variable:\\local:PSScriptRoot` name what `function:Join-Path` and `variable:PSScriptRoot` do. A
# route built from constants (`'fun' + 'ction:Join-Path'`) is read the same way; an empty or wildcard tail fails closed. A `data r
# { ... }` section binds $r like an assignment: the receiver origin is unknown, $PSScriptRoot is rebound, and a destination
# variable or $Work is no longer provable.
# Not covered, and left OPEN: a freshness proof that
# crosses a dynamic-scope or deferred-execution route this scan does not model (adversary A2-A5 inputs beyond the
# scoped, trap, deferred-block and shadowed-constructor shapes above).
# The origin is data for the caller; this
# script still decides nothing. Index assignments keep the template rule: any target that is not a plain
# unscoped non-root variable is a finding. The helpers that ARE the
# runtime boundary (Publish-AttrCuda*, New-AttrCudaDirectory, Remove-AttrCuda*) legitimately hold the
# raw writes and deletes a template may not, so the policy that decides which findings are accepted
# lives in the caller (tools/repo_hygiene/test_attr3_spliced_body_scan.py: its inert-member lists and
# its per-function, per-rule, per-token reviewed allowlist), not here. This script reports every
# finding; it never decides one is acceptable.
#
# GRAMMAR (declared before ATTR3-SCANNER-HARDEN-1 r2). The scan judges the PowerShell language AST,
# System.Management.Automation.Language.Parser ParseInput / ParseFile, over (a) the generator template
# with its placeholders neutralised and (b) each helper body that Get-AttrCudaEmbeddedFunctionSource
# splices into the emitted job, read with the extractor's own regex. Rules R1 to R6 and R8 above, and the
# UNPROVEN BINDING rule, apply to both; a spliced body skips only the top-level "$Work assigned once" half of R5.
# Unbounded input fails closed (r7, declared guard contract): a parse error in a template, a spliced body, a splice source or a
# -ModulePath module is a finding (rule 'parse'; in splice mode a source's is rule 'splice', a module's rule 'splice' with token 'parse'), and an input
# file the scan cannot read (missing or locked) ends the scan with a non-zero exit and no verdict on stdout (a splice source the parser
# cannot read comes back as a parse error, so it is a 'splice' finding instead).
#
# EXPLICIT LIMITS / NON-PROMISES (booked as ATTR3-SCANNER-HARDEN-1, sol PR #133 r7; restated r2). A
# counterexample outside this grammar is debt against these lines, not a defect in the scan:
#   - No runtime evaluation. Invoke-Expression or a string built at runtime, `& $var` on a value computed
#     at runtime, and members reached through a variable that holds a type object are judged only by the
#     R3 / R4 name rules.
#   - Code a job dot-sources or imports at runtime is not scanned.
#   - Helpers that reach the job by any route other than Get-AttrCudaEmbeddedFunctionSource (string
#     concatenation, -replace, a here-string literal) are not scanned.
#   - The templates of reference-frame-runner-job.ps1 and the Attr3Footage*Job.psm1 modules (generators
#     not passed as -GeneratorPath) are not template-scanned; only their spliced helper names are
#     enumerated.
#   - Arguments passed to child executables, Start-Process -FilePath / -ArgumentList, and `reg` verbs are
#     not judged. Instance methods are allowlisted by NAME, not by receiver type. Trusted-helper
#     arguments other than the -TrustedRoot ones named under R2 are not constrained.
#   - A spliced body is scanned as a standalone function, so a $Pub / $Work / $Cache variable inside it is
#     judged by the same name-based rules as in a template, not by what the caller binds it to.
#   - The scan reads the template with placeholders neutralised, not the emitted job text.
#   - Allowlist rows in the caller (test_attr3_spliced_body_scan.py) are trusted as reviewed; their
#     reasons are not re-proven here.
#   - Every input (module, generator, template, splice source) is held open, read sharing only, from its
#     first read until the verdict is written, and every -ModulePath spelling must open the same file at
#     the end of the scan (r19); a file changed AFTER the scan ends, or a link retargeted after that
#     last check, is not seen.
# A hostile author can defeat any static lint of PowerShell -- including by editing this file -- so review
# of the template diff remains required.
#
# Output: JSON { templates: [...], violations: [ { source, line, rule, text, reason } ],
#                spliced: [ { module, name, line, bodyLength, bodySha256, callers } ],
#                splicedViolations: [ { source, module, function, line, rule, token, origin, text, reason } ] }.
# `origin` is the receiver origin of an R5 property set (see PROPERTY SETS IN BODIES), '' for every other finding.
# spliced / splicedViolations are empty unless -SpliceSource is given.

[CmdletBinding()]
param(
    [string[]]$GeneratorPath = @(),
    [string[]]$TemplateFile = @(),
    [string[]]$ModulePath = @(),
    [string[]]$SpliceSource = @(),
    # r5 (pass 6 A2, A3, A6): a test seam. With it the JSON verdict also carries costCounters, the operation counts the scaling-ratio
    # tests pin at n, 2n and 4n (route nodes read, prefix trie steps, reductions and constant folds computed), never wall-clock time.
    [switch]$CostCounters
)

$ErrorActionPreference = 'Stop'
Set-StrictMode -Version Latest
$script:scanCost = [ordered]@{ routeNodes = 0L; prefixSteps = 0L; reduceVisits = 0L; constantVisits = 0L; prefixIndexWork = 0L
                               # r10 (sol r9 pass 10 A2, A3, A5, A6): the work those passes did outside the counters above. aliasWork: alias
                               # map entries copied, summed or checked per tree; moduleNameWork: -ModulePath function names read per lookup;
                               # sessionChainWork: assignment links a session-carrier proof reads; routeChars: characters a route bucket
                               # probe reads from a name.
                               aliasWork = 0L; moduleNameWork = 0L; sessionChainWork = 0L; routeChars = 0L
                               # r11 (sol r10 pass 11 A11, pass 12 A5, A6): aliasWork also counts each name an alias resolution dequeues;
                               # literalWork: AST nodes a literal-only test or a literal text summary visits.
                               literalWork = 0L
                               # r20 (adversary pass 2 A1): arguments and format items Get-FormatLengthBound reads.
                               formatBoundWork = 0L
                               # r21 (r21 adversary pass A1): assignment records read from the per-tree assignment index.
                               assignmentReadWork = 0L
                               # r11 pass 13 A4: assignments a [scriptblock]-typed store check reads.
                               typedStoreWork = 0L
                               # r12 (sol r11 pass 13 A3): sibling entries read to find a node's position among its siblings.
                               positionWork = 0L
                               # r13 (sol r12 pass 3 A7): parent links read to find a node's tree top or whether a function encloses it.
                               treeWalkWork = 0L
                               # r15 (sol r15 pass 1 A3): characters a finding's text snippet reads from the script (Get-AstSnippet).
                               textChars = 0L
                               # r16 (sol r15 pass 3 A2 = pass 4 A2, pass 4 A7): module text characters the splice definer index reads
                               # (Get-ModuleDefinitionIndex) and caller entries the splice inventory checks.
                               spliceLookupWork = 0L
                               # r17 (sol r17 pass 1 A2): nodes an upward or receiver walk reads (the engine-flow, S2, carrier-flow and
                               # member-receiver walks), each answered from a per-node memo.
                               flowWalkWork = 0L
                               # r18 (sol r17 pass 3 A2): modules and names the module-replacement check reads (each name's first replacing
                               # module is found once per run); A3: attributed wrapper links an attributed-chain walk reads (each chain end
                               # memoized per node).
                               moduleReplacementWork = 0L; attrChainWork = 0L
                               # r18 (sol r18 pass 1 A2): nodes the safe-value search (Get-SafeConstantValue) visits.
                               safeValueWork = 0L
                               # r19 (r19 adversary pass 2 A3): bytes the scan reads from its input files (modules, generators,
                               # templates, splice sources), first reads and the end-of-scan checks alike.
                               inputReadWork = 0L }
# r18 (sol r17 pass 3 A3): the ends of each attributed chain ([scriptblock][scriptblock]$b, [ValidateNotNull()][string]$x), per node.
$script:attributedInnerMemo = [System.Collections.Generic.Dictionary[object, object]]::new([System.Collections.Generic.ReferenceEqualityComparer]::Instance)
$script:attributedOuterParentMemo = [System.Collections.Generic.Dictionary[object, object]]::new([System.Collections.Generic.ReferenceEqualityComparer]::Instance)

function Get-AttributedInner($Ast) {
    # What $Ast wraps once every type conversion and attribute is stripped ($Ast itself when it is no AttributedExpressionAst). r18 (sol
    # r17 pass 3 A3): every wrapper of a chain maps to the same end, memoized per node, so n stacked wrappers that each ask cost n links,
    # not the n(n+1)/2 a walk down from each read.
    $path = [System.Collections.Generic.List[object]]::new()
    $current = $Ast
    while ($current -is [System.Management.Automation.Language.AttributedExpressionAst]) {
        $known = $null
        if ($script:attributedInnerMemo.TryGetValue($current, [ref]$known)) { $current = $known; break }
        $script:scanCost.attrChainWork++
        $path.Add($current)
        $current = $current.Child
    }
    foreach ($wrapper in $path) { $script:attributedInnerMemo[$wrapper] = $current }
    return $current
}

function Get-AttributedOuterParent($Ast) {
    # The first ancestor of $Ast that is no AttributedExpressionAst (the assignment or expression an attributed chain sits in). r18 (sol r17
    # pass 3 A3): memoized per wrapper, as Get-AttributedInner is.
    $path = [System.Collections.Generic.List[object]]::new()
    $parent = $Ast.Parent
    while ($parent -is [System.Management.Automation.Language.AttributedExpressionAst]) {
        $known = $null
        if ($script:attributedOuterParentMemo.TryGetValue($parent, [ref]$known)) { $parent = $known; break }
        $script:scanCost.attrChainWork++
        $path.Add($parent)
        $parent = $parent.Parent
    }
    foreach ($wrapper in $path) { $script:attributedOuterParentMemo[$wrapper] = $parent }
    return $parent
}
$script:childPositions = [System.Collections.Generic.Dictionary[object, object]]::new([System.Collections.Generic.ReferenceEqualityComparer]::Instance)

function Get-ChildPosition($List, $Node) {
    # The index of $Node in the AST collection $List (PipelineElements, CommandElements), -1 when it is not there.
    # r12 (sol r11 pass 13 A3 class): read from an index of $List built once (by reference), so n nodes of one list that each ask for their
    # position cost n, not the n(n+1)/2 entries n IndexOf scans read.
    $script:scanCost.positionWork++
    $index = $null
    if (-not $script:childPositions.TryGetValue($List, [ref]$index)) {
        $index = [System.Collections.Generic.Dictionary[object, int]]::new([System.Collections.Generic.ReferenceEqualityComparer]::Instance)
        for ($i = 0; $i -lt $List.Count; $i++) { $script:scanCost.positionWork++; if (-not $index.ContainsKey($List[$i])) { $index[$List[$i]] = $i } }
        $script:childPositions[$List] = $index
    }
    $at = -1
    if ($index.TryGetValue($Node, [ref]$at)) { return $at }
    return -1
}

function Test-IfClauseCondition($If, $Node) {
    # True when $Node is the condition of one of $If's if / elseif clauses.
    # r12 (sol r11 pass 13 A3): the conditions are one set per if statement, built once, so n carriers in n clauses of one statement cost
    # n, not the n(n+1)/2 comparisons a clause search per carrier made.
    $script:scanCost.positionWork++
    $conditions = $null
    if (-not $script:childPositions.TryGetValue($If, [ref]$conditions)) {
        $conditions = [System.Collections.Generic.HashSet[object]]::new([System.Collections.Generic.ReferenceEqualityComparer]::Instance)
        foreach ($clause in $If.Clauses) { $script:scanCost.positionWork++; [void]$conditions.Add($clause.Item1) }
        $script:childPositions[$If] = $conditions
    }
    return $conditions.Contains($Node)
}
# r5 (pass 6 A6): Get-ConstantTyped is memoized per AST node, so a caller that folds every node of a '+' chain stays linear.
$script:constantTypedMemo = [System.Collections.Generic.Dictionary[object, object]]::new([System.Collections.Generic.ReferenceEqualityComparer]::Instance)
# r20 (adversary pass A1 sibling): the nodes whose fold passed the depth bound (Get-ConstantTyped).
$script:constantOverflowNodes = [System.Collections.Generic.HashSet[object]]::new([System.Collections.Generic.ReferenceEqualityComparer]::Instance)
# r5 (pass 7 A1): Get-LiteralTextSummary's per-node memo.
$script:literalTextMemo = [System.Collections.Generic.Dictionary[object, object]]::new([System.Collections.Generic.ReferenceEqualityComparer]::Instance)
# r11 (sol r10 pass 12 A5): each node's children (one walk per tree) and each node's literal fragment summary, memoized.
$script:astChildIndex = [System.Collections.Generic.Dictionary[object, object]]::new([System.Collections.Generic.ReferenceEqualityComparer]::Instance)
$script:fragmentSummaryMemo = [System.Collections.Generic.Dictionary[object, object]]::new([System.Collections.Generic.ReferenceEqualityComparer]::Instance)
# r11 pass 13 A4: the [scriptblock]-typed store verdict per tree and variable name.
$script:typedStoreMemo = [System.Collections.Generic.Dictionary[object, object]]::new([System.Collections.Generic.ReferenceEqualityComparer]::Instance)
# r9: Get-VariableParameterSpellings reads a command's own parameter set with module auto-loading off; the modules that hold the
# cmdlets with variable parameters of their own (Tee-Object, Invoke-WebRequest, ...) are loaded here so those resolve.
Import-Module Microsoft.PowerShell.Utility, Microsoft.PowerShell.Management -ErrorAction SilentlyContinue
# ATTR3-SCAN-UNBOUNDED-SOUNDNESS-1 r2 (r1 pass 3 A13): Start-ThreadJob's parameters are read the same way (E4 binds its literal block), so
# the module that holds it is loaded too; without it the stock command reads as one the scan cannot bind.
foreach ($threadJobModule in @('Microsoft.PowerShell.ThreadJob', 'ThreadJob')) {
    if ($null -ne (Get-Command Start-ThreadJob -ErrorAction SilentlyContinue)) { break }
    Import-Module $threadJobModule -ErrorAction SilentlyContinue
}

# `pwsh -File` cannot pass an array, so ';'-separated lists are accepted too.
$GeneratorPath = @($GeneratorPath | ForEach-Object { $_ -split ';' } | Where-Object { $_ })
$TemplateFile = @($TemplateFile | ForEach-Object { $_ -split ';' } | Where-Object { $_ })
$ModulePath = @($ModulePath | ForEach-Object { $_ -split ';' } | Where-Object { $_ })
$SpliceSource = @($SpliceSource | ForEach-Object { $_ -split ';' } | Where-Object { $_ })
if ($ModulePath.Count -eq 0) {
    # ATTR3-FOOTAGE-BIND-1 PR-B round 4b: playback-attr-3-cuda-job.ps1 also embeds functions from
    # AttrCudaOwnerFootage.psm1 (the private owner-footage workspace), moved out of
    # AttrCudaArtifacts.psm1 so that module stays free of any footage knowledge -- see that
    # module's own header. Both are scanned by default so a caller that names neither still gets
    # the templates' full module-function vocabulary.
    $ModulePath = @(
        (Join-Path $PSScriptRoot '..\profiling\bachelor\AttrCudaArtifacts.psm1'),
        (Join-Path $PSScriptRoot '..\profiling\bachelor\AttrCudaOwnerFootage.psm1'),
        # UM-DISPLAY-SELECT-AND-LOG-1 round 3: the shared display-identity parser the job embeds
        # (ConvertFrom-GuiSmokeDisplayLog / Get-GuiSmokeDisplayIdentity), a pinned closure sibling.
        (Join-Path $PSScriptRoot '..\profiling\gui-smoke-display-identity.ps1')
    )
}

$allowedCmdlets = @(
    'ConvertFrom-Json', 'ConvertTo-Json', 'Expand-Archive', 'Export-Csv', 'ForEach-Object', 'Get-ChildItem',
    'Get-CimInstance', 'Get-Content', 'Get-Date', 'Get-FileHash', 'Get-Process', 'Import-Csv', 'Join-Path',
    'Measure-Object', 'New-Item', 'Out-Null', 'Select-Object', 'Select-String', 'Sort-Object', 'Split-Path',
    'Start-Process', 'Start-Sleep', 'Test-Path', 'Where-Object', 'Write-Output', 'reg'
)
$mutatorParams = @{
    'new-item'       = @('Path')
    'expand-archive' = @('DestinationPath')
    'export-csv'     = @('LiteralPath', 'Path')
    'start-process'  = @('RedirectStandardOutput', 'RedirectStandardError')
}
$childExecutables = @('vsLocator', 'psExe', 'cuobjdump', 'exportTool', 'nvcc')
$allowedStatic = @(
    'double::Parse', 'double::TryParse', 'Environment::GetEnvironmentVariable',
    'Globalization.CultureInfo::InvariantCulture', 'Globalization.NumberStyles::Float',
    'Guid::NewGuid', 'int::MaxValue', 'int::MinValue',
    'IO.File::ReadAllText', 'IO.Path::GetFileNameWithoutExtension', 'IO.Path::GetFullPath',
    'math::Ceiling', 'math::Floor', 'math::Pow', 'math::Round', 'math::Sqrt', 'regex::Escape', 'regex::Matches',
    'string::IsNullOrWhiteSpace', 'StringComparison::OrdinalIgnoreCase',
    'System.Collections.Generic.List[object]::new', 'System.Collections.Specialized.OrderedDictionary::new'
)
$allowedInstance = @('Add', 'Contains', 'ContainsKey', 'Kill', 'Replace', 'StartsWith', 'Substring',
    'ToLowerInvariant', 'ToString', 'ToUniversalTime', 'ToUpperInvariant', 'Trim', 'WaitForExit')
$rootVariables = @('Work', 'Pub', 'Cache', 'AgentRoot', 'Root')
$canonicalWork = @("Join-Path `$AgentRoot `"work\`$JobId`"", "Join-Path 'C:\mlvtmp' `$JobId")
$allowedEnv = @('TEMP', 'TMP')
$buildEnvCleared = @('INCLUDE', 'LIB', 'LIBPATH')   # UM-DLLPAIR-VCVARS-PATH-OVERFLOW-1: only ever cleared (= $null); see R5

$violations = [System.Collections.Generic.List[object]]::new()
$scanned = [System.Collections.Generic.List[string]]::new()
$script:bodyMode = $false

function Get-AstSnippet($Ast, [int]$Max = 160, [switch]$FirstLine) {
    # r15 (sol r15 pass 1 A3): the first $Max characters of $Ast's text with every whitespace run collapsed to one space (what
    # `($Ast.Extent.Text -replace '\s+', ' ').Substring(0, $Max)` gives), or with -FirstLine the first $Max characters of its first line
    # as written. It is read from the script text from the node's start offset and stops after $Max characters (or 16 x $Max characters
    # read), so n nested nodes cost n x $Max characters, not the sum of their whole extents (Extent.Text copies the whole extent).
    $extent = $Ast.Extent
    $full = $null
    try { $full = $extent.StartScriptPosition.GetFullScript() } catch { $full = $null }
    $start = $extent.StartOffset
    $end = $extent.EndOffset
    if ($null -eq $full -or $start -lt 0 -or $end -gt $full.Length -or $end -lt $start) { $full = [string]$extent.Text; $start = 0; $end = $full.Length }
    $out = [System.Text.StringBuilder]::new()
    $budget = 16 * $Max
    $inSpace = $false
    $i = $start
    for (; $i -lt $end -and $out.Length -lt $Max -and $budget -gt 0; $i++) {
        $budget--
        $ch = $full[$i]
        if ($FirstLine) {
            if ($ch -eq "`n") { break }
            [void]$out.Append($ch); continue
        }
        if ([char]::IsWhiteSpace($ch)) {
            if (-not $inSpace) { [void]$out.Append(' '); $inSpace = $true }
            continue
        }
        $inSpace = $false
        [void]$out.Append($ch)
    }
    # Charged once per snippet (a probe that loads this function alone has no counter table).
    if ($null -ne (Get-Variable -Name scanCost -Scope Script -ValueOnly -ErrorAction SilentlyContinue)) { $script:scanCost.textChars += ($i - $start) }
    return $out.ToString()
}

# r20 (adversary pass A2): the most characters of one reason. A file-wide reason (an engine value escape, a $PSDefaultParameterValues
# route, a $PSScriptRoot rebinding) is copied into the finding of every call in the file, so a reason that grew with one source line
# made n calls cost n times that line: n squared characters of JSON. Each source text a reason quotes is a bounded snippet
# (Get-AstSnippet), each file-wide reason is bounded where it is kept, and each finding's reason is bounded where it is added.
$script:reasonLengthLimit = 2048

function Get-BoundedReason([string]$Reason) {
    # $Reason, or its first $script:reasonLengthLimit characters and a note that it was cut. Reads only those characters.
    if ($null -eq $script:reasonLengthLimit -or $Reason.Length -le $script:reasonLengthLimit) { return $Reason }
    return $Reason.Substring(0, $script:reasonLengthLimit) + " ... (reason cut at $($script:reasonLengthLimit) characters)"
}

function Add-Violation([string]$Source, $Ast, [string]$Rule, [string]$Reason, [string]$Origin = '', [string]$Token = '') {
    $text = Get-AstSnippet $Ast 160
    $record = [ordered]@{ source = $Source; line = $Ast.Extent.StartLineNumber; rule = $Rule; text = $text; reason = (Get-BoundedReason $Reason) }
    if ($script:bodyMode) { $record['token'] = if ($Token) { $Token } else { Get-ViolationToken $Ast }; $record['origin'] = $Origin }
    $violations.Add($record)
}

function Get-ViolationToken($Ast) {
    # The offending construct in one short stable word, so a reviewed allowlist row can name it
    # (spliced-body findings only): the command name, Type::Member, .Method(), or the assignment target.
    if ($Ast -is [System.Management.Automation.Language.CommandAst]) {
        $first = $Ast.CommandElements[0]
        $name = $Ast.GetCommandName()
        if ($Ast.InvocationOperator -eq 'Dot') { return '. (dot-source)' }
        if ($Ast.InvocationOperator -eq 'Ampersand') { return '& ' + $first.Extent.Text }
        if ([string]::IsNullOrEmpty($name)) { return $first.Extent.Text }
        if ($name -ieq 'New-Object') {
            # New-Object can instantiate any type (a StreamWriter is a file write), so the type is part of the token.
            $typeArgs = Get-NamedArguments $Ast @('TypeName')
            if ($typeArgs.Count -eq 1 -and $null -ne $typeArgs[0]) { return "$name $($typeArgs[0].Extent.Text)" }
            if ($Ast.CommandElements.Count -gt 1 -and $Ast.CommandElements[1] -isnot [System.Management.Automation.Language.CommandParameterAst]) { return "$name $($Ast.CommandElements[1].Extent.Text)" }
        }
        return $name
    }
    if ($Ast -is [System.Management.Automation.Language.InvokeMemberExpressionAst] -and -not $Ast.Static) { return '.' + $Ast.Member.Extent.Text + '()' }
    if ($Ast -is [System.Management.Automation.Language.MemberExpressionAst]) {
        if ($Ast.Static -and $Ast.Expression -is [System.Management.Automation.Language.TypeExpressionAst]) { return $Ast.Expression.TypeName.FullName + '::' + $Ast.Member.Extent.Text }
        return $Ast.Extent.Text
    }
    if ($Ast -is [System.Management.Automation.Language.AssignmentStatementAst]) { return $Ast.Left.Extent.Text }
    if ($Ast -is [System.Management.Automation.Language.FunctionDefinitionAst]) { return 'function ' + $Ast.Name }
    if ($Ast -is [System.Management.Automation.Language.FileRedirectionAst]) { return 'redirection' }
    return $Ast.GetType().Name
}

function Get-ShadowingDefinitions($Root, [string[]]$Names) {
    # Every function definition, and every Set-Alias / New-Alias, that gives one of $Names (case-insensitively, and
    # whatever its scope prefix) a meaning of the scanned script's own. The scan evaluates Join-Path, Split-Path and
    # New-Object by their stock behaviour (a provable destination, a bound module, a fresh object); a script that
    # redefines one of them makes that evaluation say nothing about what the script runs.
    # Each result is { Ast; Kind }: 'definition' (a function, or an alias whose name argument is a string constant naming
    # one of $Names), 'computed-alias' (an alias command whose name argument the scan cannot read as a string constant,
    # so it could name any command) or 'provider-path' (an alias: / function: drive path or variable that could define
    # one). Get-ShadowReason words each kind for the caller.
    # r9: each result also carries Order, the walk position of the node that produced it (a later reader merges per-name answers by it).
    $found = [System.Collections.Generic.List[object]]::new()
    $seen = @{}
    $order = -1
    foreach ($n in @($Root.FindAll({ param($x) $true }, $true))) {
        $order++
        $kind = Get-ShadowKind $n $Names
        if (-not $kind) { continue }
        $ast = $n
        if ($kind -eq 'provider-path') {
            # Report the statement that uses the path, not the bare string inside it.
            while ($null -ne $ast.Parent -and $ast -isnot [System.Management.Automation.Language.CommandAst] -and $ast -isnot [System.Management.Automation.Language.AssignmentStatementAst]) { $ast = $ast.Parent }
            if ($ast -isnot [System.Management.Automation.Language.CommandAst] -and $ast -isnot [System.Management.Automation.Language.AssignmentStatementAst]) { $ast = $n }
        }
        $key = "$kind|$($ast.Extent.StartOffset)|$($ast.Extent.EndOffset)"
        if ($seen.ContainsKey($key)) { continue }
        $seen[$key] = $true
        $found.Add([pscustomobject]@{ Ast = $ast; Kind = $kind; Order = $order })
    }
    return $found.ToArray()
}

function Get-ShadowReason([string]$Kind, [string]$Consequence) {
    switch ($Kind) {
        'computed-alias' { return "an alias command whose name is not a string constant could shadow a command this scan evaluates$Consequence" }
        'provider-path' { return "an alias: or function: path could define a command (a shadow) named like one this scan evaluates$Consequence" }
        'computed-rename' { return "a rename, move, copy or item command with an operand that is not a string constant could install a command (a shadow) named like one this scan evaluates$Consequence" }
        default { return "a function or alias named like a command this scan evaluates shadows it$Consequence" }
    }
}

function Test-ShadowedName([string]$Value, [string[]]$Names) {
    # A name with its scope prefix (global:Join-Path) removed, compared case-insensitively, whole or (r12c adversary A3) after any
    # module qualifier: an alias named 'AttrCudaArtifacts\Get-AttrCudaEmbeddedFunctionSource' runs in place of that spelling.
    $plain = $Value -replace '^[A-Za-z]+:', ''
    $bare = $plain.Substring($plain.LastIndexOf('\') + 1)
    @($Names | Where-Object { $_ -ieq $plain -or $_ -ieq $bare }).Count -gt 0
}

function Get-AliasNameArguments($Command, [string]$Cmdlet = 'Set-Alias') {
    # What Set-Alias / New-Alias binds to -Name: every -Name argument (any unique prefix, separated or colon form), or,
    # when none, the first positional element -- skipping the value each preceding parameter consumes. A splat is returned
    # as itself (it can carry a name the scan cannot read).
    # -vb and -db are the common switches' aliases; read as value parameters they would swallow the name that follows.
    $switches = @('PassThru', 'Force', 'Confirm', 'WhatIf', 'Verbose', 'Debug', 'vb', 'db')
    $arguments = [System.Collections.Generic.List[object]]::new()
    $elements = $Command.CommandElements
    foreach ($element in @($elements | Select-Object -Skip 1)) {
        if ($element -is [System.Management.Automation.Language.VariableExpressionAst] -and $element.Splatted) { $arguments.Add($element) }
    }
    $named = Get-NamedArguments $Command @('Name') $Cmdlet
    foreach ($argument in $named) { if ($null -ne $argument) { $arguments.Add($argument) } }
    if ($named.Count -eq 0) {
        for ($i = 1; $i -lt $elements.Count; $i++) {
            $element = $elements[$i]
            if ($element -is [System.Management.Automation.Language.CommandParameterAst]) {
                $isSwitch = @($switches | Where-Object { $_.StartsWith($element.ParameterName, [StringComparison]::OrdinalIgnoreCase) }).Count -gt 0
                if ($null -eq $element.Argument -and -not $isSwitch -and $i + 1 -lt $elements.Count -and $elements[$i + 1] -isnot [System.Management.Automation.Language.CommandParameterAst]) { $i++ }
                continue
            }
            if ($element -is [System.Management.Automation.Language.VariableExpressionAst] -and $element.Splatted) { continue }
            $arguments.Add($element)
            break
        }
    }
    return , $arguments
}

$script:providerRoutePattern = '^\s*(?:[A-Za-z0-9_.]+\\)?(?:alias|function)::?'

function Get-ProviderLeaf([string]$Path) {
    # What a provider path names once its drive or provider prefix is gone. PowerShell's globber drops leading whitespace, '.\' and
    # './' segments and doubled separators, and a scope qualifier (local: script: private: global:) may sit before or between
    # them ('./Join-Path', '\\Join-Path', '\\local:Join-Path', 'local:./Join-Path'). Every comparison of an alias: / function: /
    # variable: tail goes through here, so none of them reads './Join-Path' as a different name from 'Join-Path'.
    $text = $Path
    do {
        $previous = $text
        $text = $text -replace '^(?:\s|\.{1,2}[\\/]|[\\/])+', ''
        $text = $text -replace '^[A-Za-z]+:', ''
    } while ($text -cne $previous)
    return $text.Trim()
}

function Get-RoutedLeaf([string]$Value) {
    # $null when $Value is not an alias: / function: route, otherwise the normalized name the route ends in.
    if ($Value -notmatch $script:providerRoutePattern) { return $null }
    return (Get-ProviderLeaf ($Value -replace $script:providerRoutePattern, ''))
}

function Test-RouteTailUnproven([string]$Leaf, [string[]]$Names) {
    # Nothing after the drive, a wildcard, a computed part or a separator still inside the tail ('x/../Join-Path'): the name comes
    # from somewhere else, so it is unproven (fails closed).
    return ($Leaf -eq '' -or $Leaf -match '[*?\[\]$(\\/]' -or (Test-ShadowedName $Leaf $Names))
}

function Get-TypeNameText($TypeName) {
    # r19 (sol r18 pass 3 A1, A3): the name a type is matched by, WITHOUT its assembly. TypeName.FullName carries the assembly of an
    # assembly-qualified spelling ([System.Char, System.Private.CoreLib] is 'System.Char,System.Private.CoreLib'; a Version= or
    # Culture= suffix too), and PowerShell resolves that spelling to the same type (probed on 7.6: it casts 102 to 'f', ::Create
    # returns a ScriptBlock, an assembly-qualified [ref] writes its variable), so every check that REFUSES a type (the script-block
    # patterns, [ref], the session-type patterns, the [char] census, the [Alias()] attribute) reads this instead. TypeName.Name is the
    # name without the assembly for a plain, array or generic type name. r19 pass 1 A5: never where the scan ALLOWS or FOLDS (an allow-list,
    # a constant fold, a reported origin): an assembly-qualified spelling may name ANOTHER assembly's type of that name, so there the
    # full spelling (TypeName.FullName) is compared and refused, as before.
    if ($null -eq $TypeName) { return '' }
    return [string]$TypeName.Name
}

function Test-TypeNameQualified($TypeName) {
    # r19 pass 1 A5: $true when the spelling names an assembly ([System.Char, System.Private.CoreLib]), whose type the scan cannot know.
    if ($null -eq $TypeName) { return $false }
    return ([string]$TypeName.FullName -cne [string]$TypeName.Name)
}

function Get-UnwrappedOperand($Ast, [ref]$PassedCast, [switch]$KeepArray) {
    # The expression inside any parentheses, one-expression sub-expression or @( ), single-statement pipeline and [string] cast
    # around it; the node itself when it is none of those (or holds more than one statement). @('x') binds a string parameter as
    # 'x'; more elements, or none, are not one value. $PassedCast (optional) is set when a cast sat on the way in.
    # r13 (sol r12 pass 3 A4; pass 2 A5): -KeepArray stops at @( ): it is always an object[], which a [scriptblock] parameter or store
    # refuses (CannotConvertArgument), so a script block inside it is not a literal block for the callers that ask for one.
    while ($true) {
        if ($Ast -is [System.Management.Automation.Language.ParenExpressionAst]) { $Ast = $Ast.Pipeline; continue }
        if ($KeepArray -and $Ast -is [System.Management.Automation.Language.ArrayExpressionAst]) { break }
        if ($Ast -is [System.Management.Automation.Language.SubExpressionAst] -or $Ast -is [System.Management.Automation.Language.ArrayExpressionAst]) {
            if ($Ast.SubExpression.Statements.Count -ne 1) { break }
            $Ast = $Ast.SubExpression.Statements[0]; continue
        }
        if ($Ast -is [System.Management.Automation.Language.PipelineAst]) {
            if ($Ast.PipelineElements.Count -ne 1) { break }
            $Ast = $Ast.PipelineElements[0]; continue
        }
        if ($Ast -is [System.Management.Automation.Language.CommandExpressionAst]) {
            if ($Ast.Redirections.Count -gt 0) { break }
            $Ast = $Ast.Expression; continue
        }
        if ($Ast -is [System.Management.Automation.Language.ConvertExpressionAst] -and $Ast.Type.TypeName.FullName -ieq 'string') {
            if ($null -ne $PassedCast) { $PassedCast.Value = $true }
            $Ast = $Ast.Child; continue
        }
        break
    }
    return $Ast
}

function Get-GroupedOperand($Ast) {
    # The expression inside any parentheses and one-statement pipeline around $Ast, and nothing else looked through (Get-UnwrappedOperand also
    # opens $( ), @( ) and a [string] cast, which a script block literal's classification must not follow).
    while ($true) {
        if ($Ast -is [System.Management.Automation.Language.ParenExpressionAst]) { $Ast = $Ast.Pipeline; continue }
        if ($Ast -is [System.Management.Automation.Language.PipelineAst] -and $Ast.PipelineElements.Count -eq 1) { $Ast = $Ast.PipelineElements[0]; continue }
        if ($Ast -is [System.Management.Automation.Language.CommandExpressionAst] -and $Ast.Redirections.Count -eq 0) { $Ast = $Ast.Expression; continue }
        break
    }
    return $Ast
}

function Expand-Operands($Ast) {
    # An operand as the separate values it carries: a comma list (`'a', 'b'`, @('a', 'b')) is its elements, anything else itself.
    # A cast over a comma list is NOT split: `[string]@('fun', 'ction:Join-Path')` is one string, joined by $OFS at run time, so its
    # elements are not the values the command receives. It is returned whole; Get-ConstantString has no value for it, and the
    # callers read an operand built only from literals that has none as a fail-closed one. $OFS is never evaluated.
    $passedCast = $false
    $inner = Get-UnwrappedOperand $Ast ([ref]$passedCast)
    # An ELEMENT that is itself a comma list is not split either (r7, adversary A3): `(('variable:PSScript','Root'),'x')` binds to a
    # string[] whose first item is the inner list converted to ONE string (joined by $OFS), so it comes back whole.
    if ($inner -is [System.Management.Automation.Language.ArrayLiteralAst] -and -not $passedCast) {
        return @($inner.Elements | ForEach-Object {
            if ((Get-UnwrappedOperand $_) -is [System.Management.Automation.Language.ArrayLiteralAst]) { $_ } else { Expand-Operands $_ }
        })
    }
    return @($Ast)
}

function Get-ConstantTyped($Ast) {
    # A constant operand as @{ value = <its string>; kind = string | number | bool | null }, or $null when the scan cannot prove one.
    # The kind matters for '+': a string on the left concatenates the string form of the right ($true is 'True', $false 'False',
    # $null ''), but a number or a boolean on the left is ARITHMETIC (`1 + 2` is 3, not '12') or an error (`$true + 'x'`), and no
    # string comes out of either, so a '+' whose left is not a string has no constant value.
    # r5 (pass 6 A6 siblings :513, :2023, :2730): the answer is memoized per node, so the census and the defaults pass, which fold every
    # '+' node of a chain, cost one fold per node instead of one per node per enclosing node. Callers only read the answer.
    if ($null -eq $Ast) { return $null }
    $memoized = $null
    if ($script:constantTypedMemo.TryGetValue($Ast, [ref]$memoized)) {
        if ($null -eq $memoized -and $null -ne $script:constantOverflowNodes -and $script:constantOverflowNodes.Contains($Ast)) { $script:reduceDepthOverflow = $true }
        return $memoized
    }
    $script:scanCost.constantVisits++
    # r20 (adversary pass A1 sibling): a '+' nested past the depth bound (`& ('' + '' + ... + 'Get-Date')`, 20000 parts) recursed until
    # PowerShell ended the scan with CallDepthOverflow. Past $script:reduceDepthLimit it has no constant value (Test-ReduceDepthExceeded
    # records the overflow). A fold that overflowed is memoized as no value and its node kept in $script:constantOverflowNodes, so a
    # later read of it reports the overflow again and each node is folded once (a census that folds every '+' of the chain stays linear).
    if (Test-ReduceDepthExceeded) { return $null }
    $overflowBefore = $script:reduceDepthOverflow
    $script:reduceDepthOverflow = $false
    $script:reduceDepth++
    try { $typed = Get-ConstantTypedUncached $Ast } finally { $script:reduceDepth-- }
    $overflowed = [bool]$script:reduceDepthOverflow
    $script:reduceDepthOverflow = [bool]$overflowBefore -or $overflowed
    if ($overflowed -and $null -ne $script:constantOverflowNodes) { [void]$script:constantOverflowNodes.Add($Ast) }
    $script:constantTypedMemo[$Ast] = $typed
    return $typed
}

# r20 (adversary pass A1): the most nested folds (Get-ConstantTyped) and reductions (Get-ReducedTyped) one read may stack. A chain of
# 20000 single assignments, or a '+' of 20000 parts, recursed one PowerShell call per link until the scan died with CallDepthOverflow
# before its verdict. Past the bound a read has no value, $script:reduceDepthOverflow says why, and every caller that acts on a
# reduction fails closed on it (Get-VerifiedReduction's $script:lastReduceOverflow, Test-EngineDriveOperand).
# A chain of assignments costs no depth (Invoke-ReducePriming reduces it deepest first); the bound holds expression nesting (a '+' or a
# -f of 20000 parts), where a read is one or two PowerShell frames.
$script:reduceDepthLimit = 512
$script:reduceDepth = 0
$script:reduceDepthOverflow = $false
$script:lastReduceOverflow = $false

function Test-ReduceDepthExceeded {
    # True (and the overflow recorded) when one more nested fold or reduction would pass $script:reduceDepthLimit. A probe that loads
    # these functions alone has no limit set, and then nothing is past it.
    if ($null -eq $script:reduceDepthLimit -or [int]$script:reduceDepth -lt $script:reduceDepthLimit) { return $false }
    $script:reduceDepthOverflow = $true
    return $true
}

function Get-ConstantTypedUncached($Ast) {
    $castToString = $false
    $Ast = Get-UnwrappedOperand $Ast ([ref]$castToString)
    $typed = $null
    if ($Ast -is [System.Management.Automation.Language.StringConstantExpressionAst]) { $typed = @{ value = [string]$Ast.Value; kind = 'string' } }
    # r2 (r1 pass 3 A1): a number keeps its typed value (raw) too, so a -f format specifier ('{0:x}' -f 15 is 'f') formats it as PowerShell does.
    elseif ($Ast -is [System.Management.Automation.Language.ConstantExpressionAst]) { $typed = @{ value = [string]$Ast.Value; kind = 'number'; raw = $Ast.Value } }
    # r11 (sol r10 pass 12 A3): `[char]102L` (and 102u, 102s, 102ul, 0x66) is the character that number makes. r11 pass 13 A2: a '+'
    # with a char on its left concatenates like a string (`[char]65L + '-function.txt'` is 'A-function.txt', `[char]65 + 1` is 'A1'), so
    # its kind is 'string' and it folds like one (a char formats under -f as its one-character text).
    elseif ($Ast -is [System.Management.Automation.Language.ConvertExpressionAst] -and $Ast.Type.TypeName.FullName -match '(?i)^(System\.)?char$') {
        $number = Get-GroupedOperand $Ast.Child
        if ($number -is [System.Management.Automation.Language.ConstantExpressionAst] -and $number -isnot [System.Management.Automation.Language.StringConstantExpressionAst] -and $null -ne $number.Value) {
            try { $typed = @{ value = [string][char]$number.Value; kind = 'string' } } catch { $typed = $null }
        }
    }
    elseif ($Ast -is [System.Management.Automation.Language.VariableExpressionAst] -and -not $Ast.Splatted) {
        switch ($Ast.VariablePath.UserPath.ToLowerInvariant()) {
            'true' { $typed = @{ value = 'True'; kind = 'bool' } }
            'false' { $typed = @{ value = 'False'; kind = 'bool' } }
            'null' { $typed = @{ value = ''; kind = 'null' } }
        }
    }
    elseif ($Ast -is [System.Management.Automation.Language.ExpandableStringExpressionAst]) {
        if ($Ast.NestedExpressions.Count -eq 0) { $typed = @{ value = [string]$Ast.Value; kind = 'string' } }
    }
    elseif ($Ast -is [System.Management.Automation.Language.BinaryExpressionAst] -and $Ast.Operator -eq [System.Management.Automation.Language.TokenKind]::Plus) {
        $left = Get-ConstantTyped $Ast.Left
        $right = Get-ConstantTyped $Ast.Right
        if ($null -ne $left -and $null -ne $right -and $left.kind -eq 'string' -and $left.value.Length + $right.value.Length -le $script:reducedLengthLimit) { $typed = @{ value = $left.value + $right.value; kind = 'string' } }
    }
    if ($null -ne $typed -and $castToString) { $typed.kind = 'string'; $typed.Remove('raw') }
    return $typed
}

function Get-ConstantString($Ast) {
    # The string a command operand always evaluates to, or $null when the scan cannot prove one. Parentheses, a one-expression
    # sub-expression, @( ) of one element, a [string] cast, a quoted string with nothing to expand, a number, $true / $false /
    # $null (as 'True' / 'False' / '') and a '+' of such parts that starts with a string are all constants (Get-ConstantTyped).
    $typed = Get-ConstantTyped $Ast
    if ($null -eq $typed) { return $null }
    return $typed.value
}

function Test-BuiltFromLiteralsOnly($Ast) {
    # True when nothing in the expression is decided at run time: no variable (other than $true / $false / $null), no command and
    # no sub-expression holding one. Its value is fixed by the source text, so a scan that cannot read that value fails closed;
    # an operand that DOES hold a variable or a command is a run-time-built value, a declared limit of this scan.
    # r15 (sol r14 pass 3 A5): Find stops at the FIRST node that is not a literal, so an operand that holds a command (a nested
    # `(Get-Item -LiteralPath E).FullName` chain) costs the walk down to that command, not its whole subtree; n nested item reads each
    # re-walked every inner one (counts 36799 / 143599 / 567199 at n, 2n, 4n).
    $hit = $Ast.Find({ param($x) $script:scanCost.literalWork++
                       ($x -is [System.Management.Automation.Language.VariableExpressionAst] -and @('true', 'false', 'null') -notcontains $x.VariablePath.UserPath.ToLowerInvariant()) -or
                       $x -is [System.Management.Automation.Language.CommandAst] -or $x -is [System.Management.Automation.Language.ScriptBlockExpressionAst] -or
                       $x -is [System.Management.Automation.Language.UsingExpressionAst] }, $true)
    return ($null -eq $hit)
}

$script:itemCommands = @('set-item', 'si', 'new-item', 'ni', 'clear-item', 'cli', 'remove-item', 'ri', 'rm', 'del', 'erase', 'rd', 'rmdir',
                         'set-itemproperty', 'sp', 'new-itemproperty', 'clear-itemproperty', 'clp', 'remove-itemproperty', 'rp')

function Test-DataLiteralOperand($Ast) {
    # A literal hashtable (not cast to a string) is a value handed to a command, never a name or a path it resolves. A cast over a
    # comma list is NOT one: it is a string, the very operand the r6 rule refuses to split.
    $cast = $false
    $inner = Get-UnwrappedOperand $Ast ([ref]$cast)
    return ($inner -is [System.Management.Automation.Language.HashtableAst] -and -not $cast)
}

function Get-ShadowKind($Node, [string[]]$Names) {
    # '' when $Node shadows nothing, otherwise the kind Get-ShadowingDefinitions reports.
    $aliasCommands = @('set-alias', 'new-alias', 'sal', 'nal')
    if ($Node -is [System.Management.Automation.Language.FunctionDefinitionAst]) {
        if (Test-ShadowedName $Node.Name $Names) { return 'definition' }
        # ATTR3-SCAN-UNBOUNDED-SOUNDNESS-1 E5: an [Alias('Join-Path')] attribute names the function by that alias too.
        foreach ($aliasAttribute in (Get-FunctionAliasAttributes $Node)) {
            if ($aliasAttribute.problem) { return 'computed-alias' }
            if (Test-ShadowedName $aliasAttribute.name $Names) { return 'definition' }
        }
        return ''
    }
    if ($Node -is [System.Management.Automation.Language.CommandAst]) {
        $commandName = Get-LiteralCommandName $Node
        if ($null -eq $commandName) { return '' }
        # A module-qualified name (Microsoft.PowerShell.Utility\Set-Alias) is the same command, and so is an alias the source defines
        # for one (r10: `Set-Alias MakeAlias Set-Alias; MakeAlias Join-Path Redirect`): every name the command resolves to is read.
        $resolvedNames = @(Get-ResolvedCommandNames $Node)
        if (@($resolvedNames | Where-Object { $aliasCommands -contains $_ }).Count -eq 0) {
            # `Rename-Item -LiteralPath function:Redirect -NewName Join-Path`, `Move-Item function:Redirect New-Object`: the
            # alias: / function: path is the SOURCE and a constant elsewhere in the same command is the new name. An operand
            # written as ('Join-Path'), $('Join-Path') or 'Join-' + 'Path' is read as the constant it is; on a rename, move or
            # copy, an operand the scan cannot read as a constant, next to a route or an evaluated name, fails closed.
            $renameCommands = @('rename-item', 'rni', 'ren', 'move-item', 'mi', 'move', 'mv', 'copy-item', 'cpi', 'copy', 'cp')
            $routed = $false; $named = $false; $unreadable = $false; $fixedButUnread = $false
            # r9 adversary A2: pipeline input (`Get-Item function:Redirect | Rename-Item -NewName Join-Path`) is a source the scan
            # cannot read, so a constant new name next to it fails closed like one next to an unreadable operand.
            if ($Node.Parent -is [System.Management.Automation.Language.PipelineAst] -and (Get-ChildPosition $Node.Parent.PipelineElements $Node) -gt 0) { $unreadable = $true }
            foreach ($element in @($Node.CommandElements | Select-Object -Skip 1)) {
                $operandRoot = if ($element -is [System.Management.Automation.Language.CommandParameterAst]) { $element.Argument } else { $element }
                if ($null -eq $operandRoot) { continue }
                foreach ($operand in @(Expand-Operands $operandRoot)) {
                    $constant = Get-ConstantString $operand
                    if ($null -eq $constant) {
                        $unreadable = $true
                        if ((Test-BuiltFromLiteralsOnly $operand) -and -not (Test-DataLiteralOperand $operand)) { $fixedButUnread = $true }
                        continue
                    }
                    if ($constant -match $script:providerRoutePattern) {
                        $routed = $true
                        # A plain string is its own node's finding; a reduced one ('fun'+'ction:Join-Path') has no node of its
                        # own, so its tail is read here (empty, wildcard or computed fails closed).
                        $plain = Get-UnwrappedOperand $operand
                        if ($plain -isnot [System.Management.Automation.Language.StringConstantExpressionAst] -and
                            $plain -isnot [System.Management.Automation.Language.ExpandableStringExpressionAst] -and
                            (Test-RouteTailUnproven (Get-RoutedLeaf $constant) $Names)) { $named = $true }
                    }
                    elseif (Test-ShadowedName $constant $Names) { $named = $true }
                }
            }
            if ($routed -and $named) { return 'provider-path' }
            if (@($resolvedNames | Where-Object { $renameCommands -contains $_ }).Count -gt 0 -and ($fixedButUnread -or ($unreadable -and ($routed -or $named)))) { return 'computed-rename' }
            # An item command writes the alias: / function: drive directly (`Set-Item ([string]@('function:Join','-Path')) -Value {...}`),
            # so a path built only from literals that the scan cannot read fails closed here too, as it does on a rename.
            if (@($resolvedNames | Where-Object { $script:itemCommands -contains $_ }).Count -gt 0 -and $fixedButUnread) { return 'computed-rename' }
            return ''
        }
        # Any constant element naming a shadowed command counts, whichever parameter it follows (the conservative reading).
        foreach ($element in @($Node.CommandElements | Select-Object -Skip 1)) {
            if ($element -is [System.Management.Automation.Language.StringConstantExpressionAst] -and (Test-ShadowedName ([string]$element.Value) $Names)) { return 'definition' }
        }
        $computed = $false
        foreach ($argument in (Get-AliasNameArguments $Node)) {
            if ($argument -is [System.Management.Automation.Language.StringConstantExpressionAst]) {
                if (Test-ShadowedName ([string]$argument.Value) $Names) { return 'definition' }
            }
            else { $computed = $true }
        }
        if ($computed) { return 'computed-alias' }
        return ''
    }
    # `Set-Item alias:Join-Path ...`, `New-Item -Path function: -Name Join-Path`, `${function:Join-Path} = ...`: the
    # alias: and function: drives (or the Alias:: / Function:: providers) define commands without naming Set-Alias.
    $routePattern = $script:providerRoutePattern
    if ($Node -is [System.Management.Automation.Language.StringConstantExpressionAst] -or $Node -is [System.Management.Automation.Language.ExpandableStringExpressionAst]) {
        $value = [string]$Node.Value
        $rest = Get-RoutedLeaf $value
        if ($null -eq $rest) { return '' }
        if (Test-RouteTailUnproven $rest $Names) { return 'provider-path' }
        return ''
    }
    if ($Node -is [System.Management.Automation.Language.VariableExpressionAst]) {
        $user = $Node.VariablePath.UserPath
        # ${function:\Join-Path} and ${function:/Join-Path} name the same command as ${function:Join-Path}.
        # A wildcard or empty tail (${function:Get-AttrCudaEmbeddedFunctionSourc?}) names a command the scan cannot read: it fails closed.
        if ($user -match '^(?i:alias|function):(.*)$' -and (Test-RouteTailUnproven (Get-ProviderLeaf $Matches[1]) $Names)) { return 'provider-path' }
    }
    return ''
}

function Get-ModuleFunctionNames([string]$Path) {
    $tokens = $null; $errors = $null
    $ast = [System.Management.Automation.Language.Parser]::ParseFile((Resolve-Path -LiteralPath $Path).ProviderPath, [ref]$tokens, [ref]$errors)
    Get-AstFunctionNames $ast
}

function Get-AstFunctionNames($Ast) {
    # The functions a parsed module defines (Get-ModuleFunctionNames on a tree already read). r12 (sol r12 pass 1 A4): the run's module
    # inventory is read from the trees the module loop captured, never from a second read of the file that may hold other bytes by then.
    @($Ast.FindAll({ param($n) $n -is [System.Management.Automation.Language.FunctionDefinitionAst] }, $false) | ForEach-Object { $_.Name })
}

function Get-VariableName($VariableAst) {
    # UserPath carries any scope qualifier ("script:x", "env:TEMP"); split it off.
    $user = $VariableAst.VariablePath.UserPath
    $index = $user.IndexOf(':')
    if ($index -ge 0) { return [pscustomobject]@{ scope = $user.Substring(0, $index); name = $user.Substring($index + 1) } }
    return [pscustomobject]@{ scope = ''; name = $user }
}

function Get-NamedArguments($Command, [string[]]$Names, [string]$Cmdlet = '') {
    # PowerShell binds a parameter by any unique PREFIX of its name or of one of its aliases (-M for -ModulePath,
    # -RSO for Start-Process -RedirectStandardOutput), so a one-character prefix and the cmdlet's own aliases
    # count. -Cmdlet names the cmdlet whose aliases to add; a script function has none to look up.
    $found = [System.Collections.Generic.List[object]]::new()
    $elements = $Command.CommandElements
    $cmdletInfo = if ($Cmdlet) { Get-Command -Name $Cmdlet -CommandType Cmdlet, Function -ErrorAction SilentlyContinue | Select-Object -First 1 } else { $null }
    $spellings = @{}
    foreach ($name in $Names) {
        $spellings[$name] = @($name)
        if ($null -ne $cmdletInfo -and $cmdletInfo.Parameters.ContainsKey($name)) { $spellings[$name] = @($name) + @($cmdletInfo.Parameters[$name].Aliases) }
    }
    for ($i = 1; $i -lt $elements.Count; $i++) {
        $element = $elements[$i]
        if ($element -isnot [System.Management.Automation.Language.CommandParameterAst]) { continue }
        foreach ($name in $Names) {
            if (@($spellings[$name] | Where-Object { $_.StartsWith($element.ParameterName, [StringComparison]::OrdinalIgnoreCase) }).Count -gt 0 -and $element.ParameterName.Length -ge 1) {
                if ($null -ne $element.Argument) { $found.Add($element.Argument) }
                elseif ($i + 1 -lt $elements.Count -and $elements[$i + 1] -isnot [System.Management.Automation.Language.CommandParameterAst]) { $found.Add($elements[$i + 1]) }
                else { $found.Add($null) }
            }
        }
    }
    return , $found
}

function Get-PositionalCount($Command, [string[]]$SwitchNames = @()) {
    # Elements that are neither a parameter nor the value consumed by the preceding parameter. Switch
    # parameters (-Force, -NoTypeInformation) consume nothing, so a value following one is counted
    # as positional -- conservative for the mutators, which never need a positional argument.
    # -SwitchNames replaces the mutators' list with the switches of another command (the extractor's own are
    # Verbose and Debug), because a short prefix such as -N would otherwise be read as -NoNewWindow.
    $switchNames = if ($SwitchNames.Count -gt 0) { $SwitchNames } else { @('Force', 'NoTypeInformation', 'PassThru', 'Wait', 'NoNewWindow', 'Recurse', 'Confirm', 'WhatIf', 'Append', 'NoClobber', 'Verbose', 'Debug', 'vb', 'db') }
    $elements = $Command.CommandElements
    $count = 0
    for ($i = 1; $i -lt $elements.Count; $i++) {
        $element = $elements[$i]
        if ($element -is [System.Management.Automation.Language.CommandParameterAst]) {
            $isSwitch = @($switchNames | Where-Object { $_.StartsWith($element.ParameterName, [StringComparison]::OrdinalIgnoreCase) }).Count -gt 0
            if ($null -eq $element.Argument -and -not $isSwitch -and $i + 1 -lt $elements.Count -and $elements[$i + 1] -isnot [System.Management.Automation.Language.CommandParameterAst]) { $i++ }
            continue
        }
        $count++
    }
    return $count
}

function Test-SafeChild($Ast) {
    if ($Ast -is [System.Management.Automation.Language.CommandExpressionAst]) {
        if ($Ast.Redirections.Count -gt 0) { return $false }
        $Ast = $Ast.Expression
    }
    if ($Ast -isnot [System.Management.Automation.Language.StringConstantExpressionAst]) { return $false }
    $value = [string]$Ast.Value
    if ([string]::IsNullOrWhiteSpace($value)) { return $false }
    if ($value -match '\.\.|:|^[\\/]|[*?\[\]]') { return $false }
    return $true
}

function Get-AssignmentTarget($Left) {
    # What an assignment writes to, with EVERY type conversion and attribute stripped: `[object][string]$x = ...` and
    # `[ValidateNotNull()][string]$x = ...` nest one wrapper per bracket, and each one is an AttributedExpressionAst (a
    # ConvertExpressionAst is the kind that carries a type). Stripping only the outermost leaves the next wrapper in place, and the
    # target then looks like something that is not a variable. r18 (sol r17 pass 3 A3 sibling): through the per-node chain memo.
    return (Get-AttributedInner $Left)
}

function Get-AssignmentConversionTypes($Left) {
    # The type names of every conversion wrapped around an assignment target, outermost first ([ValidateNotNull()] is not one).
    $types = [System.Collections.Generic.List[string]]::new()
    while ($Left -is [System.Management.Automation.Language.AttributedExpressionAst]) {
        if ($Left -is [System.Management.Automation.Language.ConvertExpressionAst]) { $types.Add($Left.Type.TypeName.FullName) }
        $Left = $Left.Child
    }
    return $types.ToArray()
}

function Get-AssignmentsTo($Root, [string]$Name) {
    # Every assignment under $Root whose target is the variable $Name (scope qualifier ignored, case-insensitive), in document order.
    # EXPORT-VENUE-LEG-1 r15: read from a per-tree index built by ONE walk of the tree. Test-VariableMayHoldSession follows an assignment
    # chain one variable at a time, and the walk it used to make per variable cost the whole tree each time: about 30 s per member with a
    # computed name on DualVenueRunner.psm1 (the real scan then ran past its 600 s bound on a hosted runner). The result is the same list.
    $found = $null
    if ((Get-AssignmentIndex $Root).TryGetValue($Name, [ref]$found)) {
        if ($null -ne $script:scanCost -and $script:scanCost.Contains('assignmentReadWork')) { $script:scanCost.assignmentReadWork += $found.Count }
        return @($found)
    }
    return @()
}

function Get-AssignmentIndex($Root) {
    # The per-tree index Get-AssignmentsTo reads (variable name -> its assignments in document order), built by ONE walk of the tree.
    if (-not $script:assignmentIndexes.ContainsKey($Root)) {
        $index = [System.Collections.Generic.Dictionary[string, object]]::new([StringComparer]::OrdinalIgnoreCase)
        foreach ($n in @($Root.FindAll({ param($x) $x -is [System.Management.Automation.Language.AssignmentStatementAst] }, $true))) {
            $left = Get-AssignmentTarget $n.Left
            if ($left -isnot [System.Management.Automation.Language.VariableExpressionAst]) { continue }
            $target = (Get-VariableName $left).name
            if (-not $index.ContainsKey($target)) { $index[$target] = [System.Collections.Generic.List[object]]::new() }
            $index[$target].Add($n)
        }
        $script:assignmentIndexes[$Root] = $index
    }
    return , $script:assignmentIndexes[$Root]
}

function Get-AssignmentCount($Root, [string]$Name) {
    # r21 (adversary pass A1 class): how many assignments bind $Name, read from the index without copying its list (one record charged).
    $found = $null
    if ($null -ne $script:scanCost -and $script:scanCost.Contains('assignmentReadWork')) { $script:scanCost.assignmentReadWork++ }
    if ((Get-AssignmentIndex $Root).TryGetValue($Name, [ref]$found)) { return $found.Count }
    return 0
}

function Get-SingleAssignment($Root, [string]$Name) {
    # r21 (adversary pass A1): the one plain '=' to a variable that is the only assignment binding $Name, or $null. Invoke-ReducePriming
    # and the reducer asked Get-AssignmentsTo, which copies every assignment to the name, once per variable they primed: n variables
    # resting on one name assigned n times read n squared records. This reads one record, whatever the count.
    $found = $null
    if ($null -ne $script:scanCost -and $script:scanCost.Contains('assignmentReadWork')) { $script:scanCost.assignmentReadWork++ }
    if (-not (Get-AssignmentIndex $Root).TryGetValue($Name, [ref]$found) -or $found.Count -ne 1) { return $null }
    $only = $found[0]
    if ($only.Operator -ne [System.Management.Automation.Language.TokenKind]::Equals -or
        (Get-AssignmentTarget $only.Left) -isnot [System.Management.Automation.Language.VariableExpressionAst]) { return $null }
    return $only
}
$script:assignmentIndexes = [System.Collections.Generic.Dictionary[object, object]]::new([System.Collections.Generic.ReferenceEqualityComparer]::Instance)

function Get-AssignedObjectOrigin($Assignment) {
    # What one assignment to a local variable binds it to: 'literal' (a hashtable / [ordered] /
    # [pscustomobject] literal, an in-memory object nothing else holds), 'constructed:<Type>' (New-Object or
    # [Type]::new), else 'other' (a command result, a parameter default, a compound assignment, ...).
    if ($Assignment.Operator -ne [System.Management.Automation.Language.TokenKind]::Equals) { return 'other' }
    # Only these casts keep a hashtable literal an in-memory PowerShell object; any other target type (`[EventLog]@{...}`)
    # builds an instance of that type, on the left (`[T]$v = @{...}`) as well as on the right.
    $literalTypes = @('ordered', 'pscustomobject', 'hashtable')
    foreach ($type in (Get-AssignmentConversionTypes $Assignment.Left)) {
        if ($literalTypes -notcontains $type) { return 'other' }
    }
    # r9 adversary A2: an attribute on the target ([Borrow()]$r = @{}) is attached to the variable, and an
    # ArgumentTransformationAttribute replaces the value assigned (a class in the body can return Get-Item's FileInfo), so a target that
    # carries any attribute other than a conversion is not provably the literal on the right.
    for ($left = $Assignment.Left; $left -is [System.Management.Automation.Language.AttributedExpressionAst]; $left = $left.Child) {
        if ($left -isnot [System.Management.Automation.Language.ConvertExpressionAst]) { return 'other' }
    }
    $node = $Assignment.Right
    while ($true) {
        if ($node -is [System.Management.Automation.Language.PipelineAst] -and $node.PipelineElements.Count -eq 1) { $node = $node.PipelineElements[0]; continue }
        if ($node -is [System.Management.Automation.Language.CommandExpressionAst]) {
            if ($node.Redirections.Count -gt 0) { return 'other' }   # `@{} > $null` binds nothing
            $node = $node.Expression; continue
        }
        break
    }
    if ($node -is [System.Management.Automation.Language.ConvertExpressionAst]) {
        if ($literalTypes -notcontains $node.Type.TypeName.FullName) { return 'other' }
        $node = $node.Child
    }
    if ($node -is [System.Management.Automation.Language.HashtableAst]) { return 'literal' }
    if ($node -is [System.Management.Automation.Language.InvokeMemberExpressionAst] -and $node.Static -and
        $node.Member.Extent.Text -ceq 'new' -and $node.Expression -is [System.Management.Automation.Language.TypeExpressionAst]) {
        return 'constructed:' + $node.Expression.TypeName.FullName
    }
    if ($node -is [System.Management.Automation.Language.CommandAst] -and $node.GetCommandName() -ieq 'New-Object') {
        $typeArgs = Get-NamedArguments $node @('TypeName')
        $typeElement = $null
        if ($typeArgs.Count -eq 1 -and $null -ne $typeArgs[0]) { $typeElement = $typeArgs[0] }
        elseif ($typeArgs.Count -eq 0 -and $node.CommandElements.Count -gt 1 -and $node.CommandElements[1] -isnot [System.Management.Automation.Language.CommandParameterAst]) { $typeElement = $node.CommandElements[1] }
        if ($null -ne $typeElement -and $typeElement -is [System.Management.Automation.Language.StringConstantExpressionAst]) { return 'constructed:' + [string]$typeElement.Value }
    }
    return 'other'
}

function Get-ReceiverOrigin($Target, $Root) {
    # Where the object on the left of `$receiver.Member = ...` comes from, so the CALLER can tell a property set
    # on an in-memory object this body just built from one on a foreign object (`$f = Get-Item $Pub; $f.Attributes = ...`).
    # The scan reports the origin; it does not decide that one is acceptable.
    #   literal | constructed:<Type>   every assignment to the variable builds a fresh object (';'-joined if mixed)
    #   other                          some assignment binds a command / member / parameter-derived value
    #   unbound                        no assignment in the body: a parameter, loop variable or captured variable
    #   nested | scoped | complex      `$a.b.c = ...`, `$script:a.b = ...`, a receiver that is not a plain variable
    #   unproven-binding               a route this scan cannot follow may bind the variable (Get-VariableRouteBinding)
    $script:receiverRouteReason = ''
    $node = $Target
    $depth = 0
    while ($node -is [System.Management.Automation.Language.MemberExpressionAst]) {
        if ($node -is [System.Management.Automation.Language.InvokeMemberExpressionAst]) { return 'complex' }
        $depth++
        $node = $node.Expression
    }
    if ($node -isnot [System.Management.Automation.Language.VariableExpressionAst]) { return 'complex' }
    $v = Get-VariableName $node
    if ($v.scope -ne '') { return 'scoped' }
    if ($depth -gt 1) { return 'nested' }
    # Variables the engine itself binds (the pipeline's $_ / $PSItem, $args, $input, ...) are never a fresh object.
    if (@('_', 'PSItem', 'input', 'args', 'this', 'matches', 'Error', 'foreach', 'switch', 'PSBoundParameters', 'MyInvocation',
          'PSCmdlet', 'ExecutionContext', 'Host', 'PWD', 'PID', 'null', 'true', 'false', 'PSScriptRoot', 'PSCommandPath',
          'Event', 'EventArgs', 'Sender', 'SourceArgs', 'SourceEventArgs', 'StackTrace', 'LASTEXITCODE') -contains $v.name) { return 'automatic' }
    # Only an UNSCOPED assignment (or `local:`) binds this body's variable; `$script:r = ...` / `$global:r = ...` binds
    # another scope's, so the receiver may still be a caller's: it counts as a binding of unknown origin.
    $allAssignments = @(Get-AssignmentsTo $Root $v.name)
    $assignments = @($allAssignments | Where-Object {
        $left = Get-AssignmentTarget $_.Left
        @('', 'local') -contains (Get-VariableName $left).scope.ToLowerInvariant()
    })
    $origins = @($assignments | ForEach-Object { Get-AssignedObjectOrigin $_ }) + @(Get-OtherBindings $Root $v.name)
    if ($allAssignments.Count -gt $assignments.Count) { $origins += 'other' }
    # r9 (opus r8 B1, the unproven-binding class rule): Set-Variable / New-Variable / Remove-Variable / Clear-Variable / Get-Variable,
    # the variable: drive, a variable parameter and the session-state API bind the receiver by a route this origin cannot follow, so
    # the receiver is unproven, never 'literal'. The reason is kept for the separate unproven-binding finding Invoke-Scan reports.
    $script:receiverRouteReason = Get-BoundedReason (Get-VariableRoute $Root $v.name)
    if ($script:receiverRouteReason) { $origins += 'unproven-binding' }
    if ($origins.Count -eq 0) { return 'unbound' }
    # A receiver is fresh only if an assignment of a fresh object comes first, in a block that encloses the property
    # set and not across a function boundary; a later, conditional or nested-function assignment says nothing about the
    # object the property set reaches (it may be a caller's, found by dynamic scope).
    $freshAssignments = @($assignments | Where-Object { (Get-AssignedObjectOrigin $_) -ne 'other' })
    if ($freshAssignments.Count -gt 0 -and @($freshAssignments | Where-Object { Test-DominatesSetter $_ $Target }).Count -eq 0) { $origins += 'undominated' }
    # A trap that continues resumes after a throwing statement: `trap { continue }; $r = @{ x = $(throw 'bad') }; $r.Value = 99`
    # reaches the setter although the assignment never ran, so with a trap in the body no assignment proves the receiver fresh.
    elseif ($freshAssignments.Count -gt 0 -and @($Root.FindAll({ param($n) $n -is [System.Management.Automation.Language.TrapStatementAst] }, $true)).Count -gt 0) { $origins += 'undominated' }
    return (@($origins | Sort-Object -Unique) -join ';')
}

function Test-DominatesSetter($Assignment, $Setter) {
    $block = $Assignment.Parent
    if ($block -isnot [System.Management.Automation.Language.StatementBlockAst] -and $block -isnot [System.Management.Automation.Language.NamedBlockAst]) { return $false }
    if ($Assignment.Extent.EndOffset -gt $Setter.Extent.StartOffset) { return $false }
    for ($cursor = $Setter.Parent; $null -ne $cursor; $cursor = $cursor.Parent) {
        if ([object]::ReferenceEquals($cursor, $block)) { return $true }
        if ($cursor -is [System.Management.Automation.Language.FunctionDefinitionAst]) { return $false }
        # A trap body runs when an error fires, possibly before the assignment; a script block that is not an argument
        # of a command is deferred until a caller invokes it. Neither is "after the assignment, in line".
        if ($cursor -is [System.Management.Automation.Language.TrapStatementAst]) { return $false }
        if ($cursor -is [System.Management.Automation.Language.ScriptBlockExpressionAst] -and
            $cursor.Parent -isnot [System.Management.Automation.Language.CommandAst]) { return $false }
    }
    return $false
}

function Test-DataStatementBinds($Node, [string]$Name) {
    # `data r { ... }` and `data r -SupportedCommand Get-Item { ... }` bind $r to the section's result, like an assignment does.
    if ($Node -isnot [System.Management.Automation.Language.DataStatementAst] -or [string]::IsNullOrEmpty($Node.Variable)) { return $false }
    return ([string]$Node.Variable -ieq $Name)
}

function Get-DataStatementsBinding($Root, [string]$Name) {
    @($Root.FindAll({ param($n) Test-DataStatementBinds $n $Name }, $true))
}

function Get-OtherBindings($Root, [string]$Name, [switch]$SkipVariableParameters) {
    # Every way a variable gets a value besides `$v = <expr>`: a parameter ('unbound'), and a foreach variable, a
    # multi-target assignment, [ref], and -OutVariable / -ErrorVariable / ... (including their aliases and
    # prefixes), which all bind a value of unknown origin ('other'). A -XxxVariable whose argument is not a
    # literal name could name any variable, so it counts against every receiver.
    $tags = [System.Collections.Generic.List[string]]::new()
    $variableParameters = @('OutVariable', 'ErrorVariable', 'WarningVariable', 'InformationVariable', 'PipelineVariable', 'ov', 'ev', 'wv', 'iv', 'pv',
                            'Variable', 'SessionVariable', 'ResponseHeadersVariable', 'StatusCodeVariable')
    foreach ($node in $Root.FindAll({ param($n) $true }, $true)) {
        if ($node -is [System.Management.Automation.Language.ParameterAst]) {
            # `param([T]$local:r)` binds the same variable as `$r`: compare the name without its scope qualifier.
            if ((Get-VariableName $node.Name).name -ieq $Name) { $tags.Add('unbound') }
        } elseif ($node -is [System.Management.Automation.Language.ForEachStatementAst]) {
            if ((Get-VariableName $node.Variable).name -ieq $Name) { $tags.Add('other') }
        } elseif ($node -is [System.Management.Automation.Language.DataStatementAst]) {
            # `data r -SupportedCommand Get-Item { ... }` assigns the section's result to $r: a binding of unknown origin.
            if (Test-DataStatementBinds $node $Name) { $tags.Add('other') }
        } elseif ($node -is [System.Management.Automation.Language.AssignmentStatementAst]) {
            $left = Get-AssignmentTarget $node.Left
            if ($left -is [System.Management.Automation.Language.ArrayLiteralAst] -or $left -is [System.Management.Automation.Language.ParenExpressionAst]) {
                $bound = @($left.FindAll({ param($n) $n -is [System.Management.Automation.Language.VariableExpressionAst] -and (Get-VariableName $n).name -ieq $Name }, $true))
                if ($bound.Count -gt 0) { $tags.Add('other') }
            }
        } elseif ($node -is [System.Management.Automation.Language.ConvertExpressionAst]) {
            if ((Get-TypeNameText $node.Type.TypeName) -ieq 'ref' -and $node.Child -is [System.Management.Automation.Language.VariableExpressionAst] -and
                (Get-VariableName $node.Child).name -ieq $Name) { $tags.Add('other') }
        } elseif ($node -is [System.Management.Automation.Language.CommandAst] -and -not $SkipVariableParameters) {
            $elements = $node.CommandElements
            for ($i = 1; $i -lt $elements.Count; $i++) {
                $element = $elements[$i]
                if ($element -isnot [System.Management.Automation.Language.CommandParameterAst]) { continue }
                if (@($variableParameters | Where-Object { $_.StartsWith($element.ParameterName, [StringComparison]::OrdinalIgnoreCase) }).Count -eq 0) { continue }
                $value = $element.Argument
                if ($null -eq $value -and $i + 1 -lt $elements.Count -and $elements[$i + 1] -isnot [System.Management.Automation.Language.CommandParameterAst]) { $value = $elements[$i + 1] }
                if ($value -is [System.Management.Automation.Language.StringConstantExpressionAst]) {
                    # -PipelineVariable local:r / -OutVariable +r name the variable without its scope or its append marker.
                    if ((([string]$value.Value).TrimStart('+') -replace '^[A-Za-z]+:', '') -ieq $Name) { $tags.Add('other') }
                } else {
                    $tags.Add('other')
                }
            }
        }
    }
    return $tags.ToArray()
}

# ---- r10: source-defined aliases (sol r9 blocker; key attack catalogue row S-06) ----
# A literal alias the scanned source defines itself (`Set-Alias Rebind Set-Variable`) makes `Rebind` run Set-Variable, and every rule
# below that reads a command by its NAME (the variable cmdlets, the variable parameters, the item and rename commands, the alias commands
# Get-ShadowKind reads) would see `Rebind`. So every command name is first resolved through the aliases the source defines -- Set-Alias /
# New-Alias / sal / nal, the alias: drive (New-Item, Set-Item, ${alias:x} = ...), a rename, copy or move on alias: or function: -- chains
# followed to their end, and each rule runs on every name the command resolves to. An alias the scan cannot resolve makes every variable
# binding in the file unproven (Get-VariableRouteBinding), which is how the call, receiver and defaults rules fail closed.
$script:aliasDefiningCommands = @('set-alias', 'new-alias', 'sal', 'nal')
$script:aliasRoutePattern = '^\s*(?:[A-Za-z0-9_.]+\\)?alias::?'
$script:functionRoutePattern = '^\s*(?:[A-Za-z0-9_.]+\\)?function::?'
$script:aliasContexts = [System.Collections.Generic.Dictionary[object, object]]::new([System.Collections.Generic.ReferenceEqualityComparer]::Instance)
# r11 (sol r10 pass 11 A11, pass 12 A6): the most names one alias resolution (Resolve-CommandNames) may reach; past it they are unreadable.
$script:aliasClosureLimit = 32
$script:aliasClosureOverflow = $false
# r18 (sol r17 pass 3 A1): the most distinct imported alias targets (Get-ImportedAliasesUnanswered: no -ModulePath function or session
# command answers them) one tree re-checks against its own functions; past it that tree's aliases are unreadable (fail closed).
$script:importedUnansweredLimit = 32
# r11 pass 13 A5: the most infix wildcard patterns (Get-RouteBucketNodes) one name's route proof may read; past it the route is unreadable.
# r12 pass 14 A3: the head and tail wildcard patterns count toward it too.
$script:routeInfixLimit = 64
$script:routeInfixOverflow = $false
$script:importedAliases = @{ map = @{}; wildcard = [System.Collections.Generic.List[string]]::new(); problem = '' }
$script:sessionCommands = @{}

function Get-BareCommandName([string]$Name) {
    # 'Microsoft.PowerShell.Utility\Set-Variable' and 'global:Rebind' name the commands 'set-variable' and 'rebind'.
    return (($Name.Substring($Name.LastIndexOf('\') + 1)) -replace '^(?i:global|script|local|private):', '').Trim().ToLowerInvariant()
}

function Get-SessionCommand([string]$Name) {
    # The command this scan's own session answers to $Name (module auto-loading off), or $null.
    $key = $Name.ToLowerInvariant()
    if (-not $script:sessionCommands.ContainsKey($key)) {
        $PSModuleAutoLoadingPreference = 'None'
        $script:sessionCommands[$key] = Get-Command -Name ([WildcardPattern]::Escape($Name)) -ErrorAction SilentlyContinue | Select-Object -First 1
    }
    return $script:sessionCommands[$key]
}

function Test-AliasMapKey($Map, [string]$Key) {
    # r10 (sol r9 pass 10 A2): an alias map is a hashtable (a tree's own aliases, or the modules' imported ones), or an OVERLAY
    # ([pscustomobject] own + base) that a splice source or module tree reads the imported map through without copying it: own holds
    # every key the tree itself defines (with the imported targets of that key copied in first), base is the shared imported map.
    if ($Map -is [hashtable]) { return $Map.ContainsKey($Key) }
    return ($Map.own.ContainsKey($Key) -or $Map.base.ContainsKey($Key))
}

function Get-AliasMapTargets($Map, [string]$Key) {
    # The targets an alias map gives $Key (nothing when it has none): an overlay's imported targets, then the ones its tree adds.
    if ($Map -is [hashtable]) { if ($Map.ContainsKey($Key)) { return $Map[$Key] }; return }
    if ($Map.base.ContainsKey($Key)) { $Map.base[$Key] }
    if ($Map.own.ContainsKey($Key)) { $Map.own[$Key] }
}

function New-AliasTargetSet($Targets) {
    # An alias key's targets: a set (Ordinal, as List.Contains compared them) that enumerates in the order the targets were added.
    $set = [System.Collections.Generic.HashSet[string]]::new([StringComparer]::Ordinal)
    foreach ($target in @($Targets)) { [void]$set.Add([string]$target) }
    return , $set
}

function Get-AliasMapOwnSize($Map) {
    # The number of targets a tree's own share of an alias map holds (an overlay's own entries; every entry of a plain map).
    $own = if ($Map -is [hashtable]) { $Map } else { $Map.own }
    $size = 0
    # r19 (sol r18 pass 3 A2): through PSBase, as every map keyed by alias names (an alias named Values is a KEY, which PowerShell's
    # member lookup on a hashtable answers before the property; r12 pass 1 A2 class).
    foreach ($targets in $own.PSBase.Values) { $script:scanCost.aliasWork++; $size += $targets.Count }
    return $size
}

function Get-AliasTargetSetSize($Targets) {
    # The number of targets one alias-map entry holds, read from the collection itself (never enumerated): a set, a list, or one string.
    if ($null -eq $Targets) { return 0 }
    if ($Targets -is [string]) { return 1 }
    if ($Targets -is [System.Collections.ICollection]) { return $Targets.Count }
    $countProperty = $Targets.PSObject.Properties['Count']
    if ($null -ne $countProperty) { return [int]$countProperty.Value }
    return 1
}

function Get-AliasMapTargetCount($Map, [string]$Key) {
    # r11 (pass 13 A6, A7): the size of the LARGEST target set an alias map gives $Key (the tree's own entry or the imported one; each is
    # a set of distinct names), read without enumerating it. A set past the alias closure limit alone puts the closure past it.
    if ($Map -is [hashtable]) { if ($Map.ContainsKey($Key)) { return (Get-AliasTargetSetSize $Map[$Key]) }; return 0 }
    $size = 0
    if ($Map.base.ContainsKey($Key)) { $size = [Math]::Max($size, (Get-AliasTargetSetSize $Map.base[$Key])) }
    if ($Map.own.ContainsKey($Key)) { $size = [Math]::Max($size, (Get-AliasTargetSetSize $Map.own[$Key])) }
    return $size
}

function Resolve-CommandNames([string]$Name, $Map, $Wildcard) {
    # Every name $Name may run as: itself, each target the source's aliases give it (chains followed), the session's own alias
    # resolution of each, and every target of an alias whose name the scan cannot read (any command may be that alias).
    # r11 (sol r10 pass 11 A11, pass 12 A6): one resolution reaches at most $script:aliasClosureLimit names. Past it the names are
    # unreadable: $script:aliasClosureOverflow is set, the walk stops, and each caller that reads a tree's aliases makes that a problem of
    # the tree (fails closed). An n-link chain called n times used to cost every call the whole chain (n x n, and n x n x n through the
    # -Prefix census); now every call costs at most the limit, and a key with more targets than the limit is not even enumerated.
    # r11 pass 13 A6: the limit counts DISTINCT names (a name is queued once, when it is first found), so a closure of 31 names reached
    # through many repeated edges stays readable. Pass 13 A7: a target set is sized before it is enumerated, and each target read is
    # charged to aliasWork, so n calls of a name with n targets cost n checks, not n x n target reads.
    $found = [System.Collections.Generic.HashSet[string]]::new()
    $queue = [System.Collections.Generic.Queue[string]]::new()
    $add = { param($Candidate)
        $bare = Get-BareCommandName $Candidate
        if ([string]::IsNullOrEmpty($bare) -or -not $found.Add($bare)) { return }
        if ($found.Count -gt $script:aliasClosureLimit) { $script:aliasClosureOverflow = $true; return }
        $queue.Enqueue($bare) }
    . $add $Name
    # r12 (sol r11 pass 14 A1, A2): the wildcard list holds distinct canonical names (Get-AliasDefinitions), so one longer than the limit
    # is a closure past it, refused before a single target is read.
    if ((Get-AliasTargetSetSize $Wildcard) -gt $script:aliasClosureLimit) { $script:scanCost.aliasWork++; $script:aliasClosureOverflow = $true; return @($found) }
    foreach ($target in @($Wildcard)) {
        $script:scanCost.aliasWork++
        . $add $target
        if ($script:aliasClosureOverflow) { return @($found) }
    }
    while ($queue.Count -gt 0) {
        $next = $queue.Dequeue()
        $script:scanCost.aliasWork++
        if ((Get-AliasMapTargetCount $Map $next) -gt $script:aliasClosureLimit) { $script:aliasClosureOverflow = $true; break }
        foreach ($target in @(Get-AliasMapTargets $Map $next)) {
            $script:scanCost.aliasWork++
            . $add $target
            if ($script:aliasClosureOverflow) { break }
        }
        if ($script:aliasClosureOverflow) { break }
        $session = Get-SessionCommand $next
        if ($null -ne $session -and [string]$session.CommandType -eq 'Alias' -and $session.ResolvedCommandName) { . $add $session.ResolvedCommandName }
        if ($script:aliasClosureOverflow) { break }
    }
    return @($found)
}

function Get-SignedNumber($Value) {
    # r14 (sol r14 pass 1 A4): @{ value = <the number> } when $Value is a number literal under any parentheses and unary minus or plus signs
    # (`2147483648L`, `(+ 2147483648L)`, `(- (- 2))`), with the signs applied as PowerShell applies them; $null for anything else.
    $node = Get-GroupedOperand $Value
    $negate = $false
    while ($node -is [System.Management.Automation.Language.UnaryExpressionAst] -and
           ($node.TokenKind -eq [System.Management.Automation.Language.TokenKind]::Minus -or $node.TokenKind -eq [System.Management.Automation.Language.TokenKind]::Plus)) {
        if ($node.TokenKind -eq [System.Management.Automation.Language.TokenKind]::Minus) { $negate = -not $negate }
        $node = Get-GroupedOperand $node.Child
    }
    if ($node -isnot [System.Management.Automation.Language.ConstantExpressionAst] -or $node -is [System.Management.Automation.Language.StringConstantExpressionAst] -or
        $null -eq $node.Value -or $node.Value -is [string]) { return $null }
    $number = $node.Value
    if ($negate) { try { $number = -$number } catch { return $null } }
    return @{ value = $number }
}

function Test-SwitchValueConvertible($Value) {
    # True when PowerShell's binder converts the explicit switch value $Value (-NoNewScope:<value>) to a switch.
    # r13 pass 2 A1: only a constant of a convertible primitive type (IConvertible: int, long, double, decimal...) converts; a BigInteger
    # literal (1n) is refused by the binder (CannotConvertArgument), so it is a binding problem too. $true, $false and $null convert.
    # r14 (sol r13 pass 3 A6): a unary minus or plus over such a value (`(- 1)`, `(+ 1)`, `(- (- 2))`, `(- $true)`) is the number it makes,
    # which converts too. The sign is followed level by level (one AST level each, so the cost is the size of the value). Anything else
    # (a string, `(- 'x')`, `(- 1n)`, a value the scan cannot read) is not proven convertible.
    $node = Get-GroupedOperand $Value
    while ($node -is [System.Management.Automation.Language.UnaryExpressionAst] -and
           ($node.TokenKind -eq [System.Management.Automation.Language.TokenKind]::Minus -or $node.TokenKind -eq [System.Management.Automation.Language.TokenKind]::Plus)) {
        $node = Get-GroupedOperand $node.Child
    }
    if (($node -is [System.Management.Automation.Language.ConstantExpressionAst] -and $node -isnot [System.Management.Automation.Language.StringConstantExpressionAst] -and
         $node.Value -is [System.IConvertible] -and $node.Value -isnot [string]) -or
        ($node -is [System.Management.Automation.Language.VariableExpressionAst] -and -not $node.Splatted -and
         @('true', 'false', 'null') -contains $node.VariablePath.UserPath.ToLowerInvariant())) { return $true }
    # r16 (sol r15 pass 3 A4): a value PowerShell's safe evaluator reads (Get-SafeConstantValue: `([bool]1)`, `([int]2)`, `(- ([byte]1))`)
    # is the value the binder receives; it converts when it is $null, a [bool] or a number of a primitive type. A [char] and a BigInteger
    # are refused by the binder (CannotConvertArgument), as is a string or a list. Pinned against the binder itself by
    # test_r16_a4_switch_values_agree_with_the_binder.
    $safe = Get-SafeConstantValue $Value
    if ($null -eq $safe) { return $false }
    if ($null -eq $safe.value) { return $true }
    return (@([bool], [byte], [sbyte], [int16], [uint16], [int32], [uint32], [int64], [uint64], [single], [double], [decimal]) -contains $safe.value.GetType())
}

function Get-SafeConstantValue($Value) {
    # r16 (sol r15 pass 3 A4): @{ value = <the value> } when PowerShell's own safe evaluator (SafeGetValue: no command, no method call, no
    # variable but the automatic constants) reads the expression $Value and it holds no script block literal (a script block is code,
    # never an inert constant); $null otherwise.
    if ($Value -isnot [System.Management.Automation.Language.ExpressionAst]) { return $null }
    # r18 (sol r18 pass 1 A2): the search stops at the first command as well as at the first script block literal. The safe evaluator
    # reads no command, so a value that holds one is never a constant; n nested `-PassThru:([bool](Import-Module ...))` values each searched
    # every import inside them (n(n-1)/2 nodes), and now each stops at the next import down. safeValueWork counts each node visited.
    $codeNode = $Value.Find({ param($n)
        if ($null -ne $script:scanCost) { $script:scanCost.safeValueWork++ }
        $n -is [System.Management.Automation.Language.ScriptBlockExpressionAst] -or $n -is [System.Management.Automation.Language.CommandAst] }, $true)
    if ($null -ne $codeNode) { return $null }
    try { return @{ value = $Value.SafeGetValue() } } catch { return $null }
}

function Test-RedirectionMovesOutput($Redirections) {
    # r16 (sol r15 pass 4 A4): $true when one of $Redirections sends the success-stream value somewhere else: a file redirection of the
    # Output or All stream (`> f`, `>> f`, `1> f`, `*> f`) or a merge from them (`*>&1`, kept as an escape: fail closed). A redirection
    # of another stream (`2>$null`, `2>&1`, `3> f`) leaves the value where it was.
    foreach ($redirection in @($Redirections)) {
        if ($redirection.FromStream -eq [System.Management.Automation.Language.RedirectionStream]::Output -or
            $redirection.FromStream -eq [System.Management.Automation.Language.RedirectionStream]::All) { return $true }
    }
    return $false
}

function Get-BoundOperands($Command, [string]$Cmdlet, [switch]$AllSets) {
    # How PowerShell binds $Command's elements to $Cmdlet's parameters: @{ named = @{ <parameter> = <ast> }; problem = '' }. A parameter is
    # read by its exact name, an alias or a unique prefix, a switch takes no value, and the positional values go to the positional
    # parameters (in Position order) of the parameter set that holds every named one. problem is set when the command splats, names no
    # unique parameter, repeats one, or passes more positional values than the set takes.
    # r14 (sol r14 pass 1 A4): switchElements = the elements bound to a SWITCH parameter (S1 reads a signed value as inert only there).
    $result = @{ named = @{}; problem = ''; switchElements = [System.Collections.Generic.List[object]]::new() }
    $info = Get-SessionCommand $Cmdlet
    if ($null -eq $info -or $null -eq $info.Parameters) { $result.problem = "the scan cannot read the parameters of $Cmdlet"; return $result }
    $parameters = @($info.Parameters.Values)
    $positional = [System.Collections.Generic.List[object]]::new()
    $switchesNamed = [System.Collections.Generic.List[string]]::new()
    $elements = $Command.CommandElements
    for ($i = 1; $i -lt $elements.Count; $i++) {
        $element = $elements[$i]
        if ($element -is [System.Management.Automation.Language.VariableExpressionAst] -and $element.Splatted) { $result.problem = 'it splats its arguments'; return $result }
        if ($element -isnot [System.Management.Automation.Language.CommandParameterAst]) { $positional.Add($element); continue }
        $spelling = $element.ParameterName
        $match = @($parameters | Where-Object { $_.Name -ieq $spelling -or @($_.Aliases) -icontains $spelling })
        if ($match.Count -eq 0) {
            $match = @($parameters | Where-Object { $_.Name.StartsWith($spelling, [StringComparison]::OrdinalIgnoreCase) -or
                                                    @($_.Aliases | Where-Object { $_.StartsWith($spelling, [StringComparison]::OrdinalIgnoreCase) }).Count -gt 0 })
        }
        if ($match.Count -ne 1) { $result.problem = "-$spelling does not name exactly one parameter of $Cmdlet"; return $result }
        $parameter = $match[0]
        $value = $element.Argument
        # ATTR3-SCAN-UNBOUNDED-SOUNDNESS-1 r1 pass 2 A10: a switch takes no value but still selects the parameter set.
        # r12 (sol r12 pass 2 A6): a switch named twice (-NoNewScope -NoNewScope, -Verbose -vb) is ParameterAlreadyBound, like a repeated value.
        if ($parameter.SwitchParameter) {
            if ($switchesNamed.Contains($parameter.Name) -or $result.named.ContainsKey($parameter.Name)) { $result.problem = "-$($parameter.Name) is repeated"; return $result }
            # r13 (sol r12 pass 3 A4; pass 2 A5): an explicit value (-NoNewScope:'bad') is converted by the binder, which refuses a string
            # (CannotConvertArgument). r13 pass 1 A1: it converts a number, $true, $false and $null (also in parentheses: -NoNewScope:2,
            # :($true), Out-Null -Verbose:0), so those bind; any other value (a string, or one the scan cannot read) is a binding problem.
            if ($null -ne $value) {
                # r15 (sol r15 pass 1 A3 sibling): the value is named by a bounded snippet (a nested value would copy its whole extent per level).
                if (-not (Test-SwitchValueConvertible $value)) { $result.problem = "-$($parameter.Name) has a switch value the scan cannot read ($(Get-AstSnippet $value 160))"; return $result }
            }
            $switchesNamed.Add($parameter.Name); $result.switchElements.Add($element); continue
        }
        if ($null -eq $value) {
            if ($i + 1 -ge $elements.Count -or $elements[$i + 1] -is [System.Management.Automation.Language.CommandParameterAst]) { $result.problem = "-$spelling has no value"; return $result }
            $i++
            $value = $elements[$i]
        }
        # r14 (sol r14 pass 1 A4): a number (signed or not: -OutBuffer:(+ 2147483648L), -OutBuffer:2147483648L) is converted to the
        # parameter's type by the binder, which refuses one the type cannot hold (CannotConvertArgument): a binding problem.
        # r15 (sol r14 pass 3 A1 = pass 2 A1): and then validated (Get-ArgumentBindingProblem), quoted constants included.
        $valueProblem = Get-ArgumentBindingProblem $parameter $value
        if ($valueProblem) { $result.problem = $valueProblem; return $result }
        if ($result.named.ContainsKey($parameter.Name)) { $result.problem = "-$($parameter.Name) is repeated"; return $result }
        $result.named[$parameter.Name] = $value
    }
    $chosen = $null
    $fitting = [System.Collections.Generic.List[object]]::new()
    foreach ($set in @($info.ParameterSets)) {
        $setNames = @($set.Parameters | ForEach-Object { $_.Name })
        if (@(@($result.named.PSBase.Keys) + @($switchesNamed) | Where-Object { $setNames -notcontains $_ }).Count -gt 0) { continue }
        if ($null -eq $chosen -or $set.IsDefault) { $chosen = $set }
        if ($AllSets) {
            $setSlots = @($set.Parameters | Where-Object { $_.Position -ge 0 -and -not $result.named.ContainsKey($_.Name) } | Sort-Object Position)
            if ($positional.Count -le $setSlots.Count) {
                $setNamed = @{}
                foreach ($k in @($result.named.PSBase.Keys)) { $setNamed[$k] = $result.named[$k] }
                # r15 (POSITIONAL-NUMBER, sol r14 pass 3 A1 sibling): a positional value the slot's type or validation refuses means the
                # binder cannot choose this set.
                $slotsBind = $true
                for ($k = 0; $k -lt $positional.Count; $k++) {
                    if (Get-ArgumentBindingProblem $setSlots[$k] $positional[$k]) { $slotsBind = $false; break }
                    $setNamed[$setSlots[$k].Name] = $positional[$k]
                }
                if ($slotsBind) { $fitting.Add($setNamed) }
            }
        }
    }
    if ($AllSets) {
        $result['sets'] = $fitting
        if ($fitting.Count -eq 0) { $result.problem = "no parameter set of $Cmdlet holds every parameter it names and its positional values" }
        return $result
    }
    if ($null -eq $chosen) { $result.problem = "no parameter set of $Cmdlet holds every parameter it names"; return $result }
    $slots = @($chosen.Parameters | Where-Object { $_.Position -ge 0 -and -not $result.named.ContainsKey($_.Name) } | Sort-Object Position)
    if ($positional.Count -gt $slots.Count) { $result.problem = "it passes more positional values than $Cmdlet takes"; return $result }
    for ($k = 0; $k -lt $positional.Count; $k++) {
        # r15 (POSITIONAL-NUMBER): a positional value is converted and validated for its slot, as a named one is.
        $slotProblem = Get-ArgumentBindingProblem $slots[$k] $positional[$k]
        if ($slotProblem) { $result.problem = $slotProblem; return $result }
        $result.named[$slots[$k].Name] = $positional[$k]
    }
    return $result
}

function Get-ArgumentBindingProblem($Parameter, $Value) {
    # r15 (sol r14 pass 3 A1 = pass 2 A1): '' when the binder accepts the constant $Value for $Parameter, otherwise the reason. The binder
    # converts a value to the parameter's type and then runs the parameter's validation attributes (OutBuffer is [ValidateRange(0,
    # 2147483647)], so -OutBuffer:(- 1) converts to an Int32 and is still refused). Read for a number under any signs and parentheses
    # (Get-SignedNumber) and for a quoted constant ('-1', '2147483648', 'x'); any other value is not read here (''). The parameter's
    # argument transformations run first, in order, as the binder runs them (a transformation that throws is a binding problem).
    # r15 (sol r15 pass 1 A1): $null, $true, $false and a list of constants (@(1), 1, 2) are values too (Get-BindingConstant): the binder
    # refuses $null for a value-type parameter (-OutBuffer:$null) and an object[] where a scalar is required (-OutBuffer:@(1)); a mandatory
    # parameter refuses $null, '' and an empty list unless it allows them ([AllowNull], [AllowEmptyString], [AllowEmptyCollection]).
    if ($null -eq $Parameter -or $null -eq $Parameter.ParameterType -or $null -eq $Value) { return '' }
    $label = "-$($Parameter.Name) has a value"
    $attributes = @($Parameter.Attributes)
    $constant = Get-BindingConstant $Value 0
    # r15 (sol r15 pass 2 A5): a value Get-BindingConstant does not read is read by PowerShell's own safe evaluator (SafeGetValue: no
    # command, no method, no variable but the automatic constants), which reads `(- $true)`, `([int]-1)` and `@(1;2)`. A value built only
    # from literals that neither reads (`(0-1)`) is fixed by the text but unknown here: it is a binding problem unless the parameter takes
    # any value (an [object], [psobject] or [string] type, or an array of one, with no transformation and no validation). A value that
    # holds a variable or a command is a run-time value, the declared limit ('').
    if ($null -eq $constant -and $Value -is [System.Management.Automation.Language.ExpressionAst]) {
        try { $constant = @{ value = $Value.SafeGetValue() } } catch { $constant = $null }
    }
    if ($null -eq $constant) {
        if (-not (Test-BuiltFromLiteralsOnly $Value)) { return '' }
        $element = if ($Parameter.ParameterType.IsArray) { $Parameter.ParameterType.GetElementType() } else { $Parameter.ParameterType }
        $checked = @($attributes | Where-Object { $_ -is [System.Management.Automation.ArgumentTransformationAttribute] -or $_ -is [System.Management.Automation.ValidateArgumentsAttribute] }).Count -gt 0
        if (-not $checked -and @([object], [psobject], [string]) -contains $element) { return '' }
        return "$label built from literals the scan cannot read ($(Get-AstSnippet $Value 160)), which its type or validation may refuse"
    }
    $raw = $constant.value
    foreach ($transform in @($attributes | Where-Object { $_ -is [System.Management.Automation.ArgumentTransformationAttribute] })) {
        try { $raw = $transform.Transform($ExecutionContext, $raw) }
        catch { return "$label its argument transformation refuses ($(Get-AstSnippet $Value 160))" }
    }
    $type = $Parameter.ParameterType
    if ($null -eq $raw -and $type.IsValueType -and $null -eq [Nullable]::GetUnderlyingType($type)) { return "$label of `$null, which its value type ($($type.Name)) refuses" }
    $mandatory = @($attributes | Where-Object { $_ -is [System.Management.Automation.ParameterAttribute] -and $_.Mandatory }).Count -gt 0
    if ($mandatory) {
        $allows = @($attributes | ForEach-Object { $_.GetType().Name })
        if ($null -eq $raw -and $allows -notcontains 'AllowNullAttribute') { return "$label of `$null, which the mandatory parameter refuses" }
        if ($raw -is [string] -and $raw.Length -eq 0 -and $allows -notcontains 'AllowEmptyStringAttribute') { return "$label of '', which the mandatory parameter refuses" }
        if ($raw -is [array] -and $raw.Count -eq 0 -and $allows -notcontains 'AllowEmptyCollectionAttribute') { return "$label of an empty list, which the mandatory parameter refuses" }
    }
    $converted = $null
    try { $converted = [System.Management.Automation.LanguagePrimitives]::ConvertTo($raw, $Parameter.ParameterType, [cultureinfo]::InvariantCulture) }
    catch { return "$label its type ($($Parameter.ParameterType.Name)) cannot hold ($(Get-AstSnippet $Value 160))" }
    $validators = [System.Collections.ObjectModel.Collection[Attribute]]::new()
    foreach ($attribute in $attributes) { if ($attribute -is [System.Management.Automation.ValidateArgumentsAttribute]) { $validators.Add($attribute) } }
    if ($validators.Count -eq 0) { return '' }
    # A PSVariable runs its validation attributes on the value it is created with (and on every later one), as the binder runs the
    # parameter's; the constructor throws when one refuses it.
    try { [void][System.Management.Automation.PSVariable]::new('attr3BindingProbe', $converted, [System.Management.Automation.ScopedItemOptions]::None, $validators) }
    catch { return "$label its validation refuses ($(Get-AstSnippet $Value 160))" }
    return ''
}

function Get-BindingConstant($Ast, [int]$Depth) {
    # r15 (sol r15 pass 1 A1): @{ value = <what the binder receives> } when $Ast is fixed by the source text: a number under any signs
    # (Get-SignedNumber), a quoted or bare string, $true / $false / $null, or a list of such values (a comma list, @( ) of one statement of
    # them, or of nothing), under parentheses; $null when the scan does not read it. A list is an object[] (nested lists nest). The depth of
    # list nesting read is at most 32 (past it the value is not read).
    if ($null -eq $Ast -or $Depth -gt 32) { return $null }
    $number = Get-SignedNumber $Ast
    if ($null -ne $number) { return @{ value = $number.value } }
    $node = Get-GroupedOperand $Ast
    if ($node -is [System.Management.Automation.Language.StringConstantExpressionAst]) { return @{ value = [string]$node.Value } }
    if ($node -is [System.Management.Automation.Language.VariableExpressionAst] -and -not $node.Splatted) {
        switch ($node.VariablePath.UserPath.ToLowerInvariant()) {
            'true' { return @{ value = $true } }
            'false' { return @{ value = $false } }
            'null' { return @{ value = $null } }
        }
        return $null
    }
    $elements = $null
    if ($node -is [System.Management.Automation.Language.ArrayLiteralAst]) { $elements = @($node.Elements) }
    elseif ($node -is [System.Management.Automation.Language.ArrayExpressionAst]) {
        $statements = @($node.SubExpression.Statements)
        if ($statements.Count -eq 0) { $elements = @() }
        elseif ($statements.Count -eq 1) {
            $inner = Get-GroupedOperand $statements[0]
            $elements = if ($inner -is [System.Management.Automation.Language.ArrayLiteralAst]) { @($inner.Elements) } else { @($statements[0]) }
        }
        else { return $null }
    }
    if ($null -eq $elements) { return $null }
    $list = [System.Collections.Generic.List[object]]::new()
    foreach ($element in $elements) {
        $part = Get-BindingConstant $element ($Depth + 1)
        if ($null -eq $part) { return $null }
        $list.Add($part.value)
    }
    return @{ value = [object[]]$list.ToArray() }
}

function Get-SingleConstant($Ast) {
    # The one string an operand binds to a [string] parameter, or $null when it is not exactly one constant.
    if ($null -eq $Ast) { return $null }
    $operands = @(Expand-Operands $Ast)
    if ($operands.Count -ne 1) { return $null }
    return (Get-ConstantString $operands[0])
}

function Test-RouteOperand($Ast, [string]$Pattern, [string]$Fragment) {
    # True when an operand names, or could name, a path on the drive $Pattern matches: its constant does, a string inside it does
    # ("alias:$name"), or it is built only from literals the scan cannot reduce whose fragments, put together, spell $Fragment.
    if ($null -eq $Ast -or (Test-DataLiteralOperand $Ast)) { return $false }
    foreach ($operand in @(Expand-Operands $Ast)) {
        $constant = Get-ConstantString $operand
        if ($null -ne $constant) { if ($constant -match $Pattern) { return $true }; continue }
        # r15 (sol r14 pass 3 A5 siblings :1292, :1295): whether a string inside the operand matches is read from the tree's index of the
        # nodes that hold such a string (Test-SubtreeHoldsMatchingString, one walk per tree and pattern), not by walking the operand, so
        # nested operands are not re-walked per command; the fragments are read only from an operand built from literals (no command
        # inside it, so no other command's operand overlaps it).
        if (Test-SubtreeHoldsMatchingString $operand $Pattern) { return $true }
        if (Test-BuiltFromLiteralsOnly $operand) {
            $fragments = -join @($operand.FindAll({ param($x) $x -is [System.Management.Automation.Language.StringConstantExpressionAst] }, $true) | ForEach-Object { [string]$_.Value })
            if ($fragments -match "(?i)$Fragment") { return $true }
        }
    }
    return $false
}

$script:matchingStringHolders = [System.Collections.Generic.Dictionary[object, object]]::new([System.Collections.Generic.ReferenceEqualityComparer]::Instance)
$script:variableFragmentIndex = [System.Collections.Generic.Dictionary[object, object]]::new([System.Collections.Generic.ReferenceEqualityComparer]::Instance)

function Join-VariableFragmentSummary($Left, $Right) {
    # The summary of the text of $Left followed by $Right: whether it holds 'variable' (any case), and its first and last 7 characters
    # (a match across the seam needs at most 7 characters from each side).
    $seam = $Left.tail + $Right.head
    $head = if ($Left.head.Length -ge 7) { $Left.head } else { $joined = $Left.head + $Right.head; $joined.Substring(0, [Math]::Min(7, $joined.Length)) }
    $tail = if ($Right.tail.Length -ge 7) { $Right.tail } else { $seam.Substring([Math]::Max(0, $seam.Length - 7)) }
    return @{ hit = ($Left.hit -or $Right.hit -or $seam -match '(?i)variable'); head = $head; tail = $tail }
}

function Test-FragmentsSpellVariable($Ast) {
    # r15 (sol r14 pass 3 A5 sibling): true when the string constants under $Ast, joined in tree order, hold 'variable'. The summaries of
    # every node of $Ast's tree are built once, children before parents (the reverse of FindAll's pre-order), from the tree's child index
    # (Get-AstChildren), so each node is summarized once however many operands ask.
    $top = Get-TreeTop $Ast
    $index = $null
    if (-not $script:variableFragmentIndex.TryGetValue($top, [ref]$index)) {
        $index = [System.Collections.Generic.Dictionary[object, object]]::new([System.Collections.Generic.ReferenceEqualityComparer]::Instance)
        $order = @($top.FindAll({ param($x) $true }, $true))
        for ($k = $order.Count - 1; $k -ge 0; $k--) {
            $node = $order[$k]
            $script:scanCost.literalWork++
            if ($node -is [System.Management.Automation.Language.StringConstantExpressionAst]) {
                $text = [string]$node.Value
                $summary = @{ hit = ($text -match '(?i)variable'); head = $text.Substring(0, [Math]::Min(7, $text.Length)); tail = $text.Substring([Math]::Max(0, $text.Length - 7)) }
            }
            else {
                $summary = @{ hit = $false; head = ''; tail = '' }
                foreach ($child in (Get-AstChildren $node)) {
                    $part = $null
                    if ($index.TryGetValue($child, [ref]$part)) { $summary = Join-VariableFragmentSummary $summary $part }
                }
            }
            $index[$node] = $summary
        }
        $script:variableFragmentIndex[$top] = $index
    }
    $found = $null
    if (-not $index.TryGetValue($Ast, [ref]$found)) { return $false }
    return [bool]$found.hit
}

function Test-SubtreeHoldsMatchingString($Ast, [string]$Pattern) {
    # r15 (sol r14 pass 3 A5 sibling): true when $Ast, or any node under it, is a string (constant or expandable) whose value matches $Pattern.
    # Per tree top and pattern, every matching string marks itself and its ancestors once (a walk stops at a node already marked), so the
    # index costs one walk of the tree plus one mark per node, and each question is one set lookup.
    $top = Get-TreeTop $Ast
    $byPattern = $null
    if (-not $script:matchingStringHolders.TryGetValue($top, [ref]$byPattern)) {
        $byPattern = [System.Collections.Generic.Dictionary[string, object]]::new([StringComparer]::Ordinal)
        $script:matchingStringHolders[$top] = $byPattern
    }
    $holders = $null
    if (-not $byPattern.TryGetValue($Pattern, [ref]$holders)) {
        $holders = [System.Collections.Generic.HashSet[object]]::new([System.Collections.Generic.ReferenceEqualityComparer]::Instance)
        foreach ($s in @($top.FindAll({ param($x) $x -is [System.Management.Automation.Language.StringConstantExpressionAst] -or $x -is [System.Management.Automation.Language.ExpandableStringExpressionAst] }, $true))) {
            if (([string]$s.Value) -notmatch $Pattern) { continue }
            for ($node = $s; $null -ne $node -and $holders.Add($node); $node = $node.Parent) { $script:scanCost.literalWork++ }
        }
        $byPattern[$Pattern] = $holders
    }
    return $holders.Contains($Ast)
}

function Get-RouteLeafName([string]$Value, [string]$Pattern) {
    # The item a constant drive path names ('alias:./Rebind' -> 'Rebind'), $null when it is not on that drive.
    if ($Value -notmatch $Pattern) { return $null }
    return (Get-ProviderLeaf ($Value -replace $Pattern, ''))
}

function Get-AliasDefinitions($Top, $InitialMap, $InitialWildcard, [switch]$TopLevelOnly, [switch]$Overlay) {
    # One pass over $Top: @{ map; wildcard; problem } with the definitions it finds added to $InitialMap / $InitialWildcard (copied).
    # -TopLevelOnly skips function bodies (a module's aliases that run when the module is imported).
    # r10 (sol r9 pass 10 A2): -Overlay (a tree read with the imported aliases, Get-AliasContext -Imported) never copies the imported map:
    # the result is an overlay whose base IS that map and whose own share holds only the keys this tree defines. n splice sources next to
    # n imported aliases copied all n of them each (n x n); now each copies only what it defines itself.
    # r12 (sol r12 pass 2 A3): a wildcard list (distinct canonical names) longer than the closure limit puts every resolution of every
    # name past it (Resolve-CommandNames), so the tree's aliases are unreadable whatever it defines: that is its problem, read without
    # copying or re-canonicalizing the list. n sources next to n imported wildcard targets no longer copy all n each.
    if ((Get-AliasTargetSetSize $InitialWildcard) -gt $script:aliasClosureLimit) {
        $script:scanCost.aliasWork++
        $unreadMap = if (-not $Overlay) { $InitialMap } else { [pscustomobject]@{ own = @{}; base = $(if ($InitialMap -is [hashtable]) { $InitialMap } else { $InitialMap.base }) } }
        return @{ map = $unreadMap; wildcard = $InitialWildcard; problem = "aliases whose names the scan cannot read, with more than $($script:aliasClosureLimit) targets" }
    }
    if ($Overlay) {
        $base = if ($InitialMap -is [hashtable]) { $InitialMap } else { $InitialMap.base }
        $ownMap = @{}
        if ($InitialMap -isnot [hashtable]) {
            # r19 (sol r18 pass 3 A2): the keys through PSBase. `Set-Alias Keys Get-Date` made .Keys the alias's own targets (get-date),
            # and .Count of the missing own['get-date'] entry threw under strict mode before the JSON (r12 pass 1 A2 class).
            foreach ($key in @($InitialMap.own.PSBase.Keys)) { $script:scanCost.aliasWork += 1 + $InitialMap.own[$key].Count; $ownMap[$key] = New-AliasTargetSet $InitialMap.own[$key] }
        }
        $map = [pscustomobject]@{ own = $ownMap; base = $base }
    }
    else {
        $map = @{}
        foreach ($key in @($InitialMap.PSBase.Keys)) { $script:scanCost.aliasWork++; $map[$key] = New-AliasTargetSet $InitialMap[$key] }
    }
    # r12 (sol r11 pass 14 A1, A2): every alias target is stored as the canonical command name it runs as (Get-BareCommandName, the name
    # Resolve-CommandNames compares), so 33 case spellings of get-date are one target, and the wildcard list holds each name once: n
    # `Set-Alias -Name $n -Value Get-Date` lines add one target, not n that every later resolution walks again.
    $wildcard = [System.Collections.Generic.List[string]]::new()
    $wildcardSeen = [System.Collections.Generic.HashSet[string]]::new([StringComparer]::Ordinal)
    foreach ($initialTarget in @($InitialWildcard)) {
        $script:scanCost.aliasWork++
        if (-not $initialTarget) { continue }
        $canonical = Get-BareCommandName ([string]$initialTarget)
        if ($wildcardSeen.Add($canonical)) { $wildcard.Add($canonical) }
    }
    $problems = [System.Collections.Generic.List[string]]::new()
    # r2 (r1 pass 3 A8): an alias command is recognised through the -Prefix values too (`Import-Module ... -Prefix Review; Set-ReviewAlias`),
    # the tree's own (read with the map so far) and, once the modules' aliases are read, every -ModulePath module's.
    # r8 (sol r7 P9-A5/A6): the modules' prefixes are one trie built once (Get-CensusModuleIndex); this tree's own go in an overlay.
    $censusIndex = New-OverlayPrefixIndex (Get-CensusModuleIndex) @((Read-TreeImportPrefixes $Top $map $wildcard).list)
    $nodes = @($Top.FindAll({ param($x) $x -is [System.Management.Automation.Language.CommandAst] -or $x -is [System.Management.Automation.Language.AssignmentStatementAst] -or
                                        $x -is [System.Management.Automation.Language.StringConstantExpressionAst] -or $x -is [System.Management.Automation.Language.ExpandableStringExpressionAst] -or
                                        $x -is [System.Management.Automation.Language.FunctionDefinitionAst] }, $true))
    if ($TopLevelOnly) {
        # r13 (sol r12 pass 3 A7 sibling): each node's answer through the memoized walk, so n nested blocks cost n links, not n(n+1)/2.
        $nodes = @($nodes | Where-Object { -not (Test-InsideFunctionDefinition $_) })
    }
    $addAlias = {
        param([string]$AliasName, [string]$Target)
        $Target = Get-BareCommandName $Target
        if ([string]::IsNullOrEmpty($AliasName) -or $AliasName -match '[*?\[\]]') {
            $script:scanCost.aliasWork++
            if ($wildcardSeen.Add($Target)) { $wildcard.Add($Target) }
            return
        }
        $key = Get-BareCommandName $AliasName
        $entries = if ($map -is [hashtable]) { $map } else { $map.own }
        # r10 (sol r10 pass 11 A6): an overlay's own entry holds only the targets THIS tree adds (Get-AliasMapTargets reads the imported
        # ones beside them), so n sources that each alias a key the modules alias to n targets copy nothing; and every entry is a set, so
        # n definitions of one key cost n adds, not n(n+1)/2 list scans.
        if (-not $entries.ContainsKey($key)) { $entries[$key] = New-AliasTargetSet @() }
        $script:scanCost.aliasWork++
        [void]$entries[$key].Add($Target)
    }
    $hasAliasRoute = $false
    $renamesWithoutSource = [System.Collections.Generic.List[string]]::new()
    foreach ($n in $nodes) {
        if ($n -is [System.Management.Automation.Language.FunctionDefinitionAst]) {
            # ATTR3-SCAN-UNBOUNDED-SOUNDNESS-1 E5: [Alias('n', ...)] on a function's param block defines the alias n -> that function.
            foreach ($aliasAttribute in (Get-FunctionAliasAttributes $n)) {
                if ($aliasAttribute.problem) { $problems.Add("$($aliasAttribute.problem) on function $($n.Name)"); continue }
                & $addAlias $aliasAttribute.name $n.Name
            }
            continue
        }
        if ($n -is [System.Management.Automation.Language.StringConstantExpressionAst] -or $n -is [System.Management.Automation.Language.ExpandableStringExpressionAst]) {
            # An alias: path anywhere but an operand of a command (`$p = 'alias:Rebind'`) reaches a command the scan does not see.
            if (([string]$n.Value) -notmatch $script:aliasRoutePattern) { continue }
            $hasAliasRoute = $true
            # Its owner is the nearest command whose operand holds it; an assignment or a block reached first means it has none.
            $owner = $n.Parent
            while ($null -ne $owner -and $owner -isnot [System.Management.Automation.Language.CommandAst] -and $owner -isnot [System.Management.Automation.Language.AssignmentStatementAst] -and
                   $owner -isnot [System.Management.Automation.Language.StatementBlockAst] -and $owner -isnot [System.Management.Automation.Language.NamedBlockAst] -and
                   -not ($owner -is [System.Management.Automation.Language.PipelineAst] -and $owner.PipelineElements.Count -gt 1)) { $owner = $owner.Parent }
            if ($owner -isnot [System.Management.Automation.Language.CommandAst]) { $problems.Add("the alias: drive path '$($n.Value)' outside a command the scan models") }
            continue
        }
        if ($n -is [System.Management.Automation.Language.AssignmentStatementAst]) {
            $left = Get-AssignmentTarget $n.Left
            if ($left -isnot [System.Management.Automation.Language.VariableExpressionAst]) { continue }
            $user = $left.VariablePath.UserPath
            if ($user -match '^(?i:alias):(.*)$') {
                $hasAliasRoute = $true
                $leaf = Get-ProviderLeaf $Matches[1]
                $target = if ($n.Operator -eq [System.Management.Automation.Language.TokenKind]::Equals) { Get-SingleConstant $n.Right } else { $null }
                if ($null -eq $target) { $problems.Add("``$(Get-AstSnippet $left 160) = ...`` with a target that is not a string constant") }
                else { & $addAlias $leaf $target }
            }
            elseif ($user -match '^(?i:function):(.*)$') {
                $leaf = Get-ProviderLeaf $Matches[1]
                $value = Get-UnwrappedOperand $n.Right -KeepArray
                if ($value -is [System.Management.Automation.Language.VariableExpressionAst] -and $value.VariablePath.UserPath -match '^(?i:function):(.*)$') { & $addAlias $leaf (Get-ProviderLeaf $Matches[1]) }
                elseif ($value -isnot [System.Management.Automation.Language.ScriptBlockExpressionAst]) { $problems.Add("``$(Get-AstSnippet $left 160) = ...`` with a body that is not a script block in the source") }
            }
            continue
        }
        $commandName = Get-LiteralCommandName $n
        if ([string]::IsNullOrEmpty($commandName)) { continue }
        $script:aliasClosureOverflow = $false
        $names = Resolve-CommandNames $commandName $map $wildcard
        # r11 (sol r10 pass 12 A6): an EMPTY prefix trie is not a prefix (the index is a hashtable whose Count was always 3), so a file
        # with no -Prefix no longer re-resolves the whole alias closure of every name a second time.
        if (-not $script:aliasClosureOverflow -and (Test-PrefixIndexHasPrefixes $censusIndex)) {
            # r3 (r2 pass 5 A1): a name the prefixes peel past the limit may be any alias command.
            $script:prefixPeelOverflow = $false
            $names = @(@(foreach ($u in @(Get-UnprefixedNames $names $censusIndex)) { if ($script:aliasClosureOverflow) { break }; Resolve-CommandNames $u $map $wildcard }) | Select-Object -Unique)
            if ($script:prefixPeelOverflow) { $script:prefixPeelOverflow = $false; $problems.Add("$commandName, a name the -Prefix values peel into more than $($script:prefixPeelLimit) names"); continue }
        }
        if ($script:aliasClosureOverflow) { $script:aliasClosureOverflow = $false; $problems.Add("$commandName, a name its aliases resolve into more than $($script:aliasClosureLimit) names"); continue }
        if (@($names | Where-Object { @('import-alias', 'ipal') -contains $_ }).Count -gt 0) { $problems.Add('Import-Alias defines aliases from a file the scan does not read'); continue }
        if (@($names | Where-Object { $script:aliasDefiningCommands -contains $_ }).Count -gt 0) {
            $bound = Get-BoundOperands $n 'Set-Alias'
            if ($bound.problem) { $problems.Add("an alias command the scan cannot read ($($bound.problem))"); continue }
            $target = Get-SingleConstant $bound.named['Value']
            if ($null -eq $target) { $problems.Add('an alias command whose target is not a string constant'); continue }
            & $addAlias (Get-SingleConstant $bound.named['Name']) $target
            continue
        }
        $operands = @($n.CommandElements | Select-Object -Skip 1 | ForEach-Object { if ($_ -is [System.Management.Automation.Language.CommandParameterAst]) { $_.Argument } else { $_ } } | Where-Object { $null -ne $_ })
        $aliasOperand = @($operands | Where-Object { Test-RouteOperand $_ $script:aliasRoutePattern 'alias' }).Count -gt 0
        $functionOperand = @($operands | Where-Object { Test-RouteOperand $_ $script:functionRoutePattern 'function' }).Count -gt 0
        if ($aliasOperand) { $hasAliasRoute = $true }
        $isItem = @($names | Where-Object { @('new-item', 'ni', 'set-item', 'si') -contains $_ }).Count -gt 0
        $renameKind = @($names | Where-Object { @('rename-item', 'rni', 'ren') -contains $_ }).Count -gt 0
        $copyKind = @($names | Where-Object { @('copy-item', 'cpi', 'copy', 'cp', 'move-item', 'mi', 'move', 'mv') -contains $_ }).Count -gt 0
        if ($renameKind -or $copyKind) {
            $cmdlet = if ($renameKind) { 'Rename-Item' } elseif (@($names | Where-Object { @('move-item', 'mi', 'move', 'mv') -contains $_ }).Count -gt 0) { 'Move-Item' } else { 'Copy-Item' }
            $bound = Get-BoundOperands $n $cmdlet
            $source = if ($bound.named.ContainsKey('Path')) { $bound.named['Path'] } else { $bound.named['LiteralPath'] }
            $destination = if ($renameKind) { $bound.named['NewName'] } else { $bound.named['Destination'] }
            $sourceText = Get-SingleConstant $source
            # A source the scan cannot read (pipeline input, a variable) may be an alias; it is judged once the whole file is read.
            if ($null -eq $sourceText) { $renamesWithoutSource.Add($n.Extent.Text); if (-not ($aliasOperand -or $functionOperand)) { continue } }
            if (-not ($aliasOperand -or $functionOperand)) { continue }
            if ($bound.problem) { $problems.Add("a rename or copy on the alias: / function: drive the scan cannot read ($($bound.problem))"); continue }
            $pattern = if ($null -ne $sourceText -and $sourceText -match $script:functionRoutePattern) { $script:functionRoutePattern } else { $script:aliasRoutePattern }
            $sourceLeaf = if ($null -ne $sourceText) { Get-RouteLeafName $sourceText $pattern } else { $null }
            if ($null -eq $sourceLeaf -or $sourceLeaf -eq '' -or $sourceLeaf -match '[*?\[\]$(\\/]') {
                if ($aliasOperand) { $problems.Add("a rename or copy on the alias: drive whose source the scan cannot read as one alias") }
                continue
            }
            $destinationText = Get-SingleConstant $destination
            $newName = if ($null -eq $destinationText) { $null } elseif ($destinationText -match $script:providerRoutePattern) { Get-ProviderLeaf ($destinationText -replace $script:providerRoutePattern, '') } else { Get-ProviderLeaf $destinationText }
            & $addAlias $newName $sourceLeaf
            continue
        }
        if ($isItem -and ($aliasOperand -or $functionOperand)) {
            $cmdlet = if (@($names | Where-Object { @('new-item', 'ni') -contains $_ }).Count -gt 0) { 'New-Item' } else { 'Set-Item' }
            $bound = Get-BoundOperands $n $cmdlet
            if ($bound.problem) { $problems.Add("$cmdlet on the alias: / function: drive the scan cannot read ($($bound.problem))"); continue }
            $path = if ($bound.named.ContainsKey('Path')) { $bound.named['Path'] } else { $bound.named['LiteralPath'] }
            $pathText = Get-SingleConstant $path
            $leaf = $null
            if ($null -ne $pathText) {
                $onAlias = $pathText -match $script:aliasRoutePattern
                $leaf = Get-RouteLeafName $pathText $(if ($onAlias) { $script:aliasRoutePattern } else { $script:functionRoutePattern })
                if ($bound.named.ContainsKey('Name')) { $leaf = if ($leaf -eq '') { Get-SingleConstant $bound.named['Name'] } else { $null } }
            }
            else { $onAlias = $aliasOperand }
            if ($onAlias) {
                $target = Get-SingleConstant $bound.named['Value']
                if ($null -eq $target) { $problems.Add("$cmdlet on the alias: drive with a target that is not a string constant"); continue }
                & $addAlias $leaf $target
            }
            else {
                $value = Get-UnwrappedOperand $bound.named['Value'] -KeepArray
                if ($null -eq $value -or $value -is [System.Management.Automation.Language.ScriptBlockExpressionAst]) { continue }
                if ($value -is [System.Management.Automation.Language.VariableExpressionAst] -and $value.VariablePath.UserPath -match '^(?i:function):(.*)$' -and $null -ne $leaf) { & $addAlias $leaf (Get-ProviderLeaf $Matches[1]) }
                else { $problems.Add("$cmdlet on the function: drive with a body that is not a script block in the source") }
            }
            continue
        }
        # Reading or removing an alias binds nothing; any other command handed an alias: path is a use the scan does not model.
        if ($aliasOperand -and @($names | Where-Object { @('get-item', 'gi', 'get-childitem', 'gci', 'ls', 'dir', 'test-path', 'get-content', 'gc', 'remove-item', 'ri', 'rm', 'del', 'erase') -contains $_ }).Count -eq 0) {
            $problems.Add("$commandName on the alias: drive, a use the scan does not model")
        }
    }
    if ($hasAliasRoute -and $renamesWithoutSource.Count -gt 0) { $problems.Add("a rename, copy or move whose source the scan cannot read, in a file that uses the alias: drive ($($renamesWithoutSource[0]))") }
    return @{ map = $map; wildcard = $wildcard; problem = $(if ($problems.Count -gt 0) { $problems[0] } else { '' }) }
}

function Get-AliasContext($Root, [switch]$Imported) {
    # The aliases the tree that holds $Root defines (Get-AliasDefinitions, repeated until an alias of an alias command adds nothing),
    # cached per tree. -Imported (a splice source) starts from the aliases the -ModulePath modules' top-level code defines. A target
    # no command answers to -- not a session command, a function the tree or a -ModulePath module defines, or another alias -- is a
    # problem: the scan cannot say what the alias runs.
    # r13 (sol r12 pass 3 A7): through the memoized walk (Get-TreeTop), not a full parent-chain walk per caller.
    $top = Get-TreeTop $Root
    if ($script:aliasContexts.ContainsKey($top)) { return $script:aliasContexts[$top] }
    # A -ModulePath module's tree is always read with the imported aliases, whoever asks first (ATTR3-SCAN-UNBOUNDED-SOUNDNESS-1 r1 A4: a
    # template's prefix or S4 check may now reach a module before the splice-source loop does).
    if (-not $Imported -and (Test-ModuleTree $top)) { $Imported = [switch]$true }
    # r10 (sol r9 pass 10 A2): a tree read with the imported aliases reads them through an overlay (Get-AliasDefinitions -Overlay), and its
    # passes compare only its OWN share, so the n imported aliases are neither copied nor summed nor re-checked per tree.
    $map = if ($Imported) { $script:importedAliases.map } else { @{} }
    # r19 pass 1 A4: the imported wildcard list is passed as the one shared object (an `@(...)` copy per tree enumerated all of it before
    # Get-AliasDefinitions refused an oversized list in one step), and its size is read from the collection, never by enumerating it.
    $wildcard = @()
    if ($Imported) { $wildcard = $script:importedAliases.wildcard }
    $before = Get-AliasTargetSetSize $wildcard
    $context = $null
    for ($pass = 0; $pass -lt 8; $pass++) {
        $context = Get-AliasDefinitions $top $map $wildcard -Overlay:$Imported
        $size = (Get-AliasMapOwnSize $context.map) + $context.wildcard.Count
        if ($size -eq $before) { break }
        $map = $context.map; $wildcard = $context.wildcard; $before = $size
        if ($pass -eq 7) { $context.problem = 'aliases of alias commands the scan stopped following after eight passes' }
    }
    if (-not $context.problem -and $Imported -and $script:importedAliases.problem) { $context.problem = "a -ModulePath module's $($script:importedAliases.problem)" }
    if (-not $context.problem) {
        # r10 (sol r9 pass 10 A6 sibling): function names by set (the tree's, cached per tree, and the modules', built once), not by list.
        $treeNames = Get-DefinedFunctionNameSet $top
        $moduleNames = Get-ModuleFunctionNameSet
        $answers = { param($Target, $AliasMap)
            foreach ($resolved in @(Resolve-CommandNames $Target $AliasMap @())) {
                if ($treeNames.Contains($resolved) -or $moduleNames.Contains($resolved)) { return $true }
                $session = Get-SessionCommand $resolved
                if ($null -ne $session -and [string]$session.CommandType -ne 'Alias') { return $true }
            }
            return $false }
        # The tree's own targets and every wildcard target are checked here. An imported target is checked once per run against the
        # modules' functions and the session (Get-ImportedAliasesUnanswered); the overlay only ADDS targets, so one answered there is
        # answered here, and only the few it leaves unanswered are checked again, against this tree's own functions.
        $ownMap = if ($context.map -is [hashtable]) { $context.map } else { $context.map.own }
        # r17 (sol r17 pass 2 A3 sibling): each distinct target is checked once (command names compare ignoring case), first-seen order.
        $targets = [System.Collections.Generic.List[string]]::new()
        $targetSeen = [System.Collections.Generic.HashSet[string]]::new([StringComparer]::OrdinalIgnoreCase)
        # r19 (sol r18 pass 3 A2 sibling): through PSBase; an alias named Values stood in for every target list, so the others went unchecked.
        foreach ($list in $ownMap.PSBase.Values) { foreach ($target in @($list)) { if ($targetSeen.Add([string]$target)) { $targets.Add([string]$target) } } }
        # r19 pass 1 A4: a tree that already has a problem (an oversized wildcard list among them) does not enumerate the list; each
        # target read is charged to aliasWork.
        if (-not $context.problem) { foreach ($target in $context.wildcard) { $script:scanCost.aliasWork++; if ($targetSeen.Add([string]$target)) { $targets.Add([string]$target) } } }
        if ($context.map -isnot [hashtable]) {
            # r18 (sol r17 pass 3 A1): the unanswered imported targets are a fixed list for the run, and each one is re-checked in every
            # tree that reads the imported map (n two-level chains A<i> -> U<i> -> Resolve-LaneLocal left n+1 of them for each of n
            # trees). A tree re-checks at most $script:importedUnansweredLimit of them; a list past it makes the tree's aliases unreadable,
            # judged in one step, so the work per tree is bounded whatever the modules define.
            $importedUnanswered = Get-ImportedAliasesUnanswered
            $script:scanCost.aliasWork++
            if ($importedUnanswered.Count -gt $script:importedUnansweredLimit) {
                $context.problem = "more than $($script:importedUnansweredLimit) targets of -ModulePath module aliases that no module function or session command answers (the scan does not re-check them in every file)"
            }
            else { foreach ($target in $importedUnanswered) { if ($targetSeen.Add([string]$target)) { $targets.Add([string]$target) } } }
        }
        if ($context.problem) { $targets.Clear() }
        foreach ($target in $targets) {
            $script:scanCost.aliasWork++
            $script:aliasClosureOverflow = $false
            $answered = & $answers $target $context.map
            # r11 (sol r10 pass 12 A6): a target whose aliases reach past the limit is unreadable, answered or not.
            if ($script:aliasClosureOverflow) { $script:aliasClosureOverflow = $false; $context.problem = "an alias whose target '$target' resolves into more than $($script:aliasClosureLimit) names"; break }
            if (-not $answered) { $context.problem = "an alias whose target '$target' is not a command the scan can resolve"; break }
        }
    }
    $script:aliasContexts[$top] = $context
    return $context
}

$script:importedAliasesFinal = $false
$script:importedUnanswered = $null

function Get-ImportedAliasesUnanswered {
    # r10 (sol r9 pass 10 A2): the targets of the modules' imported aliases that neither a -ModulePath function nor a session command
    # answers through the imported map, in map order; read once, after every module's aliases are known ($script:importedAliasesFinal).
    if ($script:importedAliasesFinal -and $null -ne $script:importedUnanswered) { return , $script:importedUnanswered }
    # r17 (sol r17 pass 2 A3): one entry per DISTINCT target (command names compare ignoring case), in first-seen order: n aliases of one
    # target were n entries, which every tree that reads the imported map re-checked (n trees x n checks of one answer).
    $moduleNames = Get-ModuleFunctionNameSet
    $unanswered = [System.Collections.Generic.List[string]]::new()
    $seenTargets = [System.Collections.Generic.HashSet[string]]::new([StringComparer]::OrdinalIgnoreCase)
    foreach ($list in $script:importedAliases.map.PSBase.Values) {
        foreach ($target in @($list)) {
            $script:scanCost.aliasWork++
            if (-not $seenTargets.Add([string]$target)) { continue }
            $answered = $false
            $script:aliasClosureOverflow = $false
            foreach ($resolved in @(Resolve-CommandNames ([string]$target) $script:importedAliases.map @())) {
                $session = Get-SessionCommand $resolved
                if ($moduleNames.Contains($resolved) -or ($null -ne $session -and [string]$session.CommandType -ne 'Alias')) { $answered = $true; break }
            }
            # r11 (sol r10 pass 11 A11): a target past the alias closure limit stays unanswered, so every tree that reads it re-checks it
            # (and finds the same overflow, a problem of that tree).
            if ($script:aliasClosureOverflow) { $script:aliasClosureOverflow = $false; $answered = $false }
            if (-not $answered) { $unanswered.Add([string]$target) }
        }
    }
    if ($script:importedAliasesFinal) { $script:importedUnanswered = $unanswered }
    return , $unanswered
}

$script:moduleTreeSet = $null
$script:moduleTreeSetFor = $null

function Test-ModuleTree($Top) {
    # r10 (sol r9 pass 10 A2 sibling): whether $Top is a -ModulePath module's tree, by a reference set built once per module list, not a
    # scan of the list per tree.
    if ($null -eq $script:moduleTreeSet -or -not [object]::ReferenceEquals($script:moduleTreeSetFor, $script:prefixModuleAsts)) {
        $script:moduleTreeSet = [System.Collections.Generic.HashSet[object]]::new([System.Collections.Generic.ReferenceEqualityComparer]::Instance)
        foreach ($tree in @($script:prefixModuleAsts)) { [void]$script:moduleTreeSet.Add($tree) }
        $script:moduleTreeSetFor = $script:prefixModuleAsts
    }
    return $script:moduleTreeSet.Contains($Top)
}

function Get-LiteralCommandName($Command) {
    # The name a CommandAst invokes when the source text fixes it: GetCommandName(), or (r10 adversary A2) the constant after `&` or
    # `.` (`& ('Rebind')`, `& 'Set-Variable'`), which GetCommandName() does not read. $null when the name is computed at run time.
    $name = $Command.GetCommandName()
    if (-not [string]::IsNullOrEmpty($name)) { return $name }
    if ($Command.InvocationOperator -eq 'Unknown' -or $Command.CommandElements.Count -eq 0) { return $null }
    return (Get-ConstantString $Command.CommandElements[0])
}

function Get-ResolvedCommandNames($Command) {
    # Every name a CommandAst may run as (Resolve-CommandNames through its tree's aliases); empty when it has no literal name.
    $name = Get-LiteralCommandName $Command
    $script:lastResolveOverflow = $false
    if ([string]::IsNullOrEmpty($name)) { return @() }
    return @(Resolve-NameThroughContext $Command $name)
}

# r15 (sol r15 pass 1 A2): set by Resolve-NameThroughContext (and cleared by Get-ResolvedCommandNames for a name it does not resolve) when
# the names it returned are a PARTIAL closure (the aliases reach past $script:aliasClosureLimit), so a caller that looks for one command
# among them (the extractor) knows the answer is unreadable instead of reading a miss.
$script:lastResolveOverflow = $false

function Resolve-NameThroughContext($Command, [string]$Name) {
    # Every name $Name may run as in the tree that holds $Command: its aliases (Resolve-CommandNames), then its -Prefix values (E5).
    $script:lastResolveOverflow = $false
    $name = $Name
    $context = Get-AliasContext $Command
    $script:aliasClosureOverflow = $false
    $names = @(Resolve-CommandNames $name $context.map $context.wildcard)
    # ATTR3-SCAN-UNBOUNDED-SOUNDNESS-1 E5: and every name an Import-Module -Prefix of the file or of a -ModulePath module maps it back to
    # (`Import-Module Microsoft.PowerShell.Utility -Prefix X; Set-XVariable ...` runs Set-Variable), aliases followed again.
    $prefixes = Get-CommandPrefixes $Command
    $all = [System.Collections.Generic.HashSet[string]]::new([string[]]$names)
    if ($prefixes.count -gt 0 -and -not $script:aliasClosureOverflow) {
        foreach ($unprefixed in @(Get-UnprefixedNames $names $prefixes.byLength)) {
            foreach ($resolved in @(Resolve-CommandNames $unprefixed $context.map $context.wildcard)) { [void]$all.Add($resolved) }
            if ($script:aliasClosureOverflow) { break }
        }
    }
    # r11 (sol r10 pass 12 A6): a name whose aliases reach past the limit is unreadable; it makes the tree's alias context a problem (every
    # binding the tree could reach is unproven), as the alias census itself does for each command it reads.
    if ($script:aliasClosureOverflow) {
        $script:aliasClosureOverflow = $false
        $script:lastResolveOverflow = $true
        if (-not $context.problem) { $context.problem = "$Name, a name its aliases resolve into more than $($script:aliasClosureLimit) names" }
    }
    return @($all)
}

# ---- r9: the unproven-binding class rule (opus r8 B1/B2, sol r8 L2) ----
# Eight rounds each closed one construct that changes WHICH module or object a name binds to at run time, and the next key found
# another of the same class. The rule is the class, not the instance: a route this scan cannot evaluate statically makes the
# binding UNPROVEN, and the scan reports that (fails closed) instead of reading the module or object it would merely assume.
$script:variableCommands = @('set-variable', 'sv', 'set', 'new-variable', 'nv', 'remove-variable', 'rv', 'clear-variable', 'clv', 'get-variable', 'gv')
$script:variableRoute = '^\s*(?:[A-Za-z0-9_.]+\\)?variable::?\s*[\\/]?(.*)$'
$script:variableParameterSpellings = @{}
$script:variableParameterTable = @(@{ Full = 'ErrorVariable'; Alias = 'ev'; Min = 6 }, @{ Full = 'WarningVariable'; Alias = 'wv'; Min = 8 }, @{ Full = 'InformationVariable'; Alias = 'iv'; Min = 12 },
                                   @{ Full = 'OutVariable'; Alias = 'ov'; Min = 4 }, @{ Full = 'PipelineVariable'; Alias = 'pv'; Min = 1 },
                                   # r7 (adversary A2): the cmdlets with a variable parameter of their own. -Var is the shortest -Variable (Tee-Object); -Va is
                                   # also -Value, so it is not read as one -- unless the command's own parameter set says it is (r9, below).
                                   @{ Full = 'Variable'; Alias = ''; Min = 3 }, @{ Full = 'SessionVariable'; Alias = ''; Min = 8 },
                                   @{ Full = 'ResponseHeadersVariable'; Alias = ''; Min = 16 }, @{ Full = 'StatusCodeVariable'; Alias = ''; Min = 11 })

function Test-NameMatchesPattern([string]$Name, [string]$Pattern) {
    # $Name -like $Pattern; a pattern PowerShell cannot parse as a wildcard counts as a match (fails closed).
    try { return ($Name -like $Pattern) } catch { return $true }
}

function Test-VariableTailReaches([string]$Leaf, [string]$Name) {
    # A variable: tail that names $Name or could: empty, computed, a separator still inside it, or a wildcard that matches it.
    return ($Leaf -eq '' -or $Leaf -match '[$(\\/]' -or (Test-NameMatchesPattern $Name $Leaf))
}

function Get-MemberNameValue($Member) {
    # The name a member access reads, or $null when the source text does not fix it. A quoted name is its parsed value; a name
    # built only from literals (.('Get' + 'VariableValue'), .$('Session' + 'State')) is folded as an operand is (Get-ConstantString).
    if ($Member -is [System.Management.Automation.Language.StringConstantExpressionAst]) { return [string]$Member.Value }
    return (Get-ConstantString $Member)
}

# The engine-bound variables that are, or can hand back, the session itself ($PSCmdlet.SessionState, $ExecutionContext.SessionState,
# $MyInvocation.MyCommand.Module.SessionState, $Host.Runspace.SessionStateProxy). The engine-bound inputs ($_, $PSItem, $input, $args)
# carry whatever was handed in, so they count only in a tree that names a session root somewhere (`$PSCmdlet | % { $_.$m }`).
$script:sessionRootVariables = @('PSCmdlet', 'ExecutionContext', 'Host', 'MyInvocation', 'this')
$script:engineInputVariables = @('_', 'PSItem', 'input', 'args')
$script:sessionMemberNames = @('SessionState', 'SessionStateProxy', 'PSVariable', 'GetVariableValue', 'InvokeCommand')
# r12 adversary A2: the engine commands whose result is, or hands back, a variable, a module (.SessionState), a command (.Module) or a
# host or runspace (.Runspace.SessionStateProxy), and the engine types such a value has.
$script:sessionCarrierCommands = @('get-variable', 'gv', 'get-module', 'gmo', 'import-module', 'ipmo', 'new-module', 'nmo', 'get-command', 'gcm',
                                   'get-host', 'get-runspace', 'get-pscallstack')
$script:sessionCarrierTypePattern = '(?i)runspace|powershell|SessionState|psvariable|Management\.Automation|psmoduleinfo|commandinfo|functioninfo|scriptblock|^host$|pshost'

function Test-SessionCarrierCommand($Command) {
    # r12 adversary A2: a command whose result may carry the session. Import-Module hands back the module only with -PassThru (any
    # prefix of it, or a splat that may hold it).
    $names = @(Get-ResolvedCommandNames $Command | Where-Object { $script:sessionCarrierCommands -contains $_ })
    if ($names.Count -eq 0) { return $false }
    # r13: every Get-Command result is a carrier, whatever -CommandType says. r12b/r12c exempted an Application-only selection of
    # one executable name once its arguments and the builtin's identity were proven, but identity cannot be proven in this grammar:
    # a dynamic module named Microsoft.PowerShell.Core (sol r12c S-08) or a function's [Alias('Get-Command')] attribute (fable r12c)
    # runs a replacement that hands back a FunctionInfo, whose .Module reaches its session state. No tracked probe needs the exception.
    if (@($names | Where-Object { @('import-module', 'ipmo') -notcontains $_ }).Count -gt 0) { return $true }
    return (Test-ImportModuleMayEmit $Command)
}

function Test-ImportModuleMayEmit($Command) {
    # r16 (sol r16 pass 1 A4): a -PassThru whose explicit value the binder converts to false (`-PassThru:$false`, `-Pas:0`,
    # `-PassThru:([int]0)`) emits no module (Test-SwitchValueProvenFalse); `-PassThru:$null` is read as present by the binder and still is one.
    # r17 (sol r17 pass 1 A1): -AsCustomObject emits the module's custom object whatever -PassThru says (its script methods reach the
    # module), so Import-Module may emit when EITHER switch is present (any prefix of two or more letters) and not proven false, or a splat
    # may hold one. Pinned against the binder by test_r17_a1_import_module_output_agrees_with_the_binder.
    return (@($Command.CommandElements | Where-Object {
        ($_ -is [System.Management.Automation.Language.CommandParameterAst] -and $_.ParameterName.Length -ge 2 -and
         ('passthru'.StartsWith($_.ParameterName.ToLowerInvariant()) -or 'ascustomobject'.StartsWith($_.ParameterName.ToLowerInvariant())) -and
         -not ($null -ne $_.Argument -and (Test-SwitchValueProvenFalse $_.Argument))) -or
        ($_ -is [System.Management.Automation.Language.VariableExpressionAst] -and $_.Splatted) }).Count -gt 0)
}

function Test-AsCustomObjectSwitch($Command) {
    # r17 (sol r17 pass 2 A1): an -AsCustomObject switch (any prefix of two or more letters) not proven false, or a splat that may hold one.
    return (@($Command.CommandElements | Where-Object {
        ($_ -is [System.Management.Automation.Language.CommandParameterAst] -and $_.ParameterName.Length -ge 2 -and
         'ascustomobject'.StartsWith($_.ParameterName.ToLowerInvariant()) -and -not ($null -ne $_.Argument -and (Test-SwitchValueProvenFalse $_.Argument))) -or
        ($_ -is [System.Management.Automation.Language.VariableExpressionAst] -and $_.Splatted) }).Count -gt 0)
}

function Test-SwitchValueProvenFalse($Value) {
    # r16 (sol r16 pass 1 A4): $true when the binder converts the explicit switch value $Value (-PassThru:<value>) to FALSE: a value it
    # converts (Test-SwitchValueConvertible) that the safe evaluator reads (Get-SafeConstantValue) as a non-null value PowerShell reads as
    # false ($false, a zero of any number type). $null converts to a PRESENT switch (Import-Module -PassThru:$null emits the module), so
    # it is never false. Pinned against the binder itself by test_r16b_a4_a_switch_proven_false_agrees_with_the_binder.
    if (-not (Test-SwitchValueConvertible $Value)) { return $false }
    $safe = Get-SafeConstantValue $Value
    if ($null -eq $safe -or $null -eq $safe.value) { return $false }
    return (-not [System.Management.Automation.LanguagePrimitives]::IsTrue($safe.value))
}

$script:prefixRenameTrees = [System.Collections.Generic.Dictionary[object, object]]::new([System.Collections.Generic.ReferenceEqualityComparer]::Instance)
$script:prefixRenameShared = $null
$script:prefixRenameSharedFor = $null
$script:moduleReplacementMemo = [System.Collections.Generic.Dictionary[string, string]]::new([StringComparer]::Ordinal)

function Get-PrefixRenameTreeEntry($Tree) {
    # One tree's share of Get-PrefixRenamedNames, read once per tree: @{ abort; list } with its Import-Module -Prefix values, and abort
    # when an Import-Module there splats or names a prefix that is not a string constant.
    if ($script:prefixRenameTrees.ContainsKey($Tree)) { return $script:prefixRenameTrees[$Tree] }
    $entry = @{ abort = $false; list = [System.Collections.Generic.List[string]]::new() }
    $imports = @($Tree.FindAll({ param($x) $x -is [System.Management.Automation.Language.CommandAst] -and
                                 @(Get-ResolvedCommandNames $x | Where-Object { @('import-module', 'ipmo') -contains $_ }).Count -gt 0 }, $true))
    foreach ($import in $imports) {
        if (@($import.CommandElements | Where-Object { $_ -is [System.Management.Automation.Language.VariableExpressionAst] -and $_.Splatted }).Count -gt 0) { $entry.abort = $true; break }
        foreach ($operand in (Get-NamedArguments $import @('Prefix') 'Import-Module')) {
            $prefix = Get-SingleConstant $operand
            if ($null -eq $prefix) { $entry.abort = $true; break }
            if ($prefix.Length -gt 0) { $entry.list.Add($prefix) }
        }
        if ($entry.abort) { break }
    }
    $script:prefixRenameTrees[$Tree] = $entry
    return $entry
}

function New-PrefixRenameSet($Trees) {
    # The prefixes of $Trees as Get-PrefixRenamedNames matches them: a set compared ignoring case (StartsWith OrdinalIgnoreCase on a
    # prefix of length L is equality of the name's L characters at that offset with it) and the sorted set of their lengths.
    $result = @{ abort = $false; set = [System.Collections.Generic.HashSet[string]]::new([StringComparer]::OrdinalIgnoreCase); lengths = [System.Collections.Generic.SortedSet[int]]::new() }
    foreach ($tree in @($Trees)) {
        $entry = Get-PrefixRenameTreeEntry $tree
        if ($entry.abort) { $result.abort = $true }
        foreach ($prefix in $entry.list) {
            $script:scanCost.prefixIndexWork++
            if ($result.set.Add($prefix)) { [void]$result.lengths.Add($prefix.Length) }
        }
    }
    return $result
}

function Get-PrefixRenamedNames($Trees, [string[]]$Targets, $SharedTrees = @()) {
    # $Targets and every name a chain of Import-Module -Prefix renames in $Trees and $SharedTrees turns into one of them, or $null when an
    # Import-Module there splats or names a prefix that is not a string constant. -Prefix P renames Verb-Noun to Verb-PNoun (a name
    # with no noun to PName), and (r12c adversary A2) a module that imports another with a prefix and exports the result composes
    # the two, so the names are unprefixed until nothing is added (each step is shorter, so it ends).
    # r9 (sol r7 P9-A6): $SharedTrees (the -ModulePath modules, the same for every splice source) are read ONCE, and a source adds only its
    # own trees' prefixes. A name is matched by one set lookup per distinct prefix length up to its own length, never by a scan of every
    # prefix, so n sources next to a module of n -Prefix imports cost n times the source's own work, not n times the module's.
    if ($null -eq $script:prefixRenameShared -or -not [object]::ReferenceEquals($script:prefixRenameSharedFor, $SharedTrees)) {
        $script:prefixRenameShared = New-PrefixRenameSet $SharedTrees
        $script:prefixRenameSharedFor = $SharedTrees
    }
    $shared = $script:prefixRenameShared
    $own = New-PrefixRenameSet $Trees
    if ($shared.abort -or $own.abort) { return $null }
    $names = [System.Collections.Generic.List[string]]::new()
    $queue = [System.Collections.Generic.Queue[string]]::new()
    foreach ($target in $Targets) { $queue.Enqueue($target) }
    while ($queue.Count -gt 0) {
        $name = $queue.Dequeue()
        if (@($names | Where-Object { $_ -ieq $name }).Count -gt 0) { continue }
        $names.Add($name)
        $dash = $name.IndexOf('-')
        $lengths = [System.Collections.Generic.SortedSet[int]]::new()
        foreach ($set in @($shared, $own)) {
            foreach ($length in $set.lengths) { if ($length -gt $name.Length) { break }; [void]$lengths.Add($length) }
        }
        foreach ($length in $lengths) {
            $script:scanCost.prefixSteps++
            # r10 (sol r9 pass 10 A4 sibling): the rename rule PowerShell applies (Get-UnprefixedNames): after the first dash only when
            # that dash is past the first character, and before the whole name only when the name it came from does not split. 'in-Path'
            # under -Prefix Jo is 'in-JoPath', never 'Join-Path', so it is no evaluated name; 'Path' under -Prefix Join- is.
            if ($dash -gt 0 -and $length -le $name.Length - $dash - 1) {
                $head = $name.Substring($dash + 1, $length)
                if ($shared.set.Contains($head) -or $own.set.Contains($head)) { $queue.Enqueue($name.Substring(0, $dash + 1) + $name.Substring($dash + 1 + $length)) }
            }
            if ($name.Length -gt $length -and $name.IndexOf('-', $length) -le $length) {
                $head = $name.Substring(0, $length)
                if ($shared.set.Contains($head) -or $own.set.Contains($head)) { $queue.Enqueue($name.Substring($length)) }
            }
        }
    }
    return , $names.ToArray()
}

function Test-TreeNamesSessionCarrier($Root) {
    # r11 adversary pass 2 (A1), widened by r12 adversary pass 2 (A1): a tree that names a session root variable, calls a command whose
    # result may carry the session (Get-Module, Get-Command, ...) or names an engine type anywhere can hand that value to any receiver
    # through a foreach variable, the pipeline's $_, a multi-target assignment or a function result
    # (`foreach ($module in @(Get-Module Extractor)) { $module.$sn... }`), so every receiver of an unfoldable member counts there.
    # A carrier command counts here only where its value flows on (a foreach source, a pipeline stage that is not the last, a block's
    # output); one assigned to a variable is that variable's (Test-VariableMayHoldSession), one tested in place (`if (Get-Command X)`)
    # hands nothing on. Only the engine types that are or reach the session count, not every System.Management.Automation type.
    if (-not $script:sessionCarrierTrees.ContainsKey($Root)) {
        $script:sessionCarrierTrees[$Root] = @($Root.FindAll({ param($x)
            ($x -is [System.Management.Automation.Language.VariableExpressionAst] -and $script:sessionRootVariables -icontains (Get-VariableName $x).name) -or
            ($x -is [System.Management.Automation.Language.CommandAst] -and (Test-SessionCarrierCommand $x) -and (Test-CarrierValueFlowsOn $x)) -or
            (($x -is [System.Management.Automation.Language.TypeExpressionAst] -or $x -is [System.Management.Automation.Language.TypeConstraintAst]) -and (Get-TypeNameText $x.TypeName) -match $script:sessionTreeTypePattern) }, $true)).Count -gt 0
    }
    return $script:sessionCarrierTrees[$Root]
}
$script:sessionCarrierTrees = @{}
$script:sessionTreeTypePattern = '(?i)(^|\.)(runspace|runspacefactory|powershell|SessionState|SessionStateProxy|psvariable|PSVariableIntrinsics|EngineIntrinsics|psmoduleinfo|commandinfo|functioninfo|scriptblock|pshost|PSCmdlet)$'

function Test-CarrierValueFlowsOn($Command) {
    $pipe = $Command.Parent
    if ($pipe -isnot [System.Management.Automation.Language.PipelineAst]) { return $true }
    if ((Get-ChildPosition $pipe.PipelineElements $Command) -lt $pipe.PipelineElements.Count - 1) { return $true }
    if ($pipe.Parent -is [System.Management.Automation.Language.StatementBlockAst] -or $pipe.Parent -is [System.Management.Automation.Language.NamedBlockAst]) { return $true }
    # r17 (sol r17 pass 1 A2 sibling): the walk stopped at the nearest statement that is not a pipeline or a command (a foreach among them),
    # so that statement is read from a per-node memo (Get-FlowStatementAncestor): n nested carriers cost n, not one walk per carrier.
    $p = Get-FlowStatementAncestor $pipe.Parent
    return ($p -is [System.Management.Automation.Language.ForEachStatementAst] -and $Command.Extent.StartOffset -ge $p.Condition.Extent.StartOffset -and
            $Command.Extent.EndOffset -le $p.Condition.Extent.EndOffset)
}

$script:flowStatementAncestors = [System.Collections.Generic.Dictionary[object, object]]::new([System.Collections.Generic.ReferenceEqualityComparer]::Instance)

function Get-FlowStatementAncestor($Start) {
    # r17: the nearest ancestor-or-self of $Start that is a statement other than a pipeline or a command ($null past the tree top). Every
    # node a walk passes is memoized with the answer, so a later walk from any of them stops there.
    $visited = [System.Collections.Generic.List[object]]::new()
    $found = $null
    for ($p = $Start; $null -ne $p; $p = $p.Parent) {
        $script:scanCost.flowWalkWork++
        $known = $null
        if ($script:flowStatementAncestors.TryGetValue($p, [ref]$known)) { $found = $known; break }
        $visited.Add($p)
        if ($p -is [System.Management.Automation.Language.StatementAst] -and $p -isnot [System.Management.Automation.Language.PipelineBaseAst] -and $p -isnot [System.Management.Automation.Language.CommandBaseAst]) { $found = $p; break }
    }
    foreach ($v in $visited) { $script:flowStatementAncestors[$v] = $found }
    return $found
}

$script:memberReceiverRoots = [System.Collections.Generic.Dictionary[object, object]]::new([System.Collections.Generic.ReferenceEqualityComparer]::Instance)

function Get-MemberReceiverRoot($Start) {
    # r17 (sol r17 pass 1 A2 sibling): the receiver a member / index chain starts at, memoized per chain node, so n unfoldable members of one
    # chain cost n, not the n(n+1)/2 links one walk per member read.
    $visited = [System.Collections.Generic.List[object]]::new()
    $node = $Start
    while ($true) {
        $script:scanCost.flowWalkWork++
        $known = $null
        if ($script:memberReceiverRoots.TryGetValue($node, [ref]$known)) { $node = $known; break }
        if ($node -is [System.Management.Automation.Language.MemberExpressionAst]) { $visited.Add($node); $node = $node.Expression; continue }
        if ($node -is [System.Management.Automation.Language.IndexExpressionAst]) { $visited.Add($node); $node = $node.Target; continue }
        break
    }
    foreach ($v in $visited) { $script:memberReceiverRoots[$v] = $node }
    return $node
}

function Test-MemberReceiverMayBeSession($Member, $Root) {
    # r11: true when the receiver of a member access whose name the scan cannot fold may be (or reach) the session: it starts at a
    # session root variable, a variable: path, a type, a command result or any other value that is not a plain variable, or a
    # variable an assignment binds from a session root, a variable command (Get-Variable) or an engine type ([runspace],
    # [powershell], System.Management.Automation.*). Only a plain variable none of whose assignments names one is not one
    # (`$table = ... | ConvertFrom-Json; $table.venues.$name`).
    # r11 adversary pass 2 (A1): in a tree that names a session root anywhere, a foreach variable, a multi-target assignment or a
    # function's result can carry it to any receiver (`foreach ($s in @($PSCmdlet)) { $s.$m... }`), so every receiver counts there.
    if (Test-TreeNamesSessionCarrier $Root) { return $true }
    $node = Get-MemberReceiverRoot $Member.Expression
    if ($node -isnot [System.Management.Automation.Language.VariableExpressionAst] -or $node.Splatted) { return $true }
    $user = $node.VariablePath.UserPath
    if ($user -match '^(?i:variable):') { return $true }
    $name = (Get-VariableName $node).name
    if ($script:sessionRootVariables -icontains $name) { return $true }
    if ($script:engineInputVariables -icontains $name) {
        return (Test-TreeNamesSessionCarrier $Root)
    }
    return (Test-VariableMayHoldSession $Root $name ([System.Collections.Generic.HashSet[string]]::new([StringComparer]::OrdinalIgnoreCase)))
}

function Test-VariableMayHoldSession($Root, [string]$Name, $Visiting) {
    # r11 adversary A1: an assignment binds $Name from a session root, a variable command, an engine type, or (followed to the end of
    # the chain: `$a = $PSCmdlet; $b = $a`) another variable that may hold one.
    # r12 adversary A2: or from a module, command, host or runspace command (`$module = Get-Module Extractor; $module.$sn.$vn.Set(...)`),
    # or a cast to an engine type (`[psmoduleinfo]$x`).
    # r10 (sol r9 pass 10 A5): answered from the tree's carrier set (Get-SessionCarrierVariables), read ONCE per tree. Each call walked the
    # assignment chain afresh with its own visited set, so n reflection calls down a chain of n plain assignments read n(n+1)/2 links.
    # $Visiting is kept for the callers' signature; the set is the same answer (a name may hold the session exactly when a chain of
    # assignments leads from it to a direct source), computed without a per-call walk.
    return (Get-SessionCarrierVariables $Root).Contains($Name)
}

$script:sessionCarrierVariables = [System.Collections.Generic.Dictionary[object, object]]::new([System.Collections.Generic.ReferenceEqualityComparer]::Instance)

function Get-SessionCarrierVariables($Root) {
    # r10 (sol r9 pass 10 A5): every variable of the tree that may hold the session, by one pass over its assignments. A name is a carrier
    # when an assignment to it reads a direct source (a session-carrier type or cast, a session-carrier command, a variable: path, a
    # session root variable, or an engine input variable in a tree that names a session carrier), or reads a variable that is a carrier.
    # The second rule is followed BACKWARDS from the direct carriers (reader -> assigned names), so each assignment is read once and each
    # link once, cycles included.
    if ($script:sessionCarrierVariables.ContainsKey($Root)) { return , $script:sessionCarrierVariables[$Root] }
    $carriers = [System.Collections.Generic.HashSet[string]]::new([StringComparer]::OrdinalIgnoreCase)
    $readers = [System.Collections.Generic.Dictionary[string, object]]::new([StringComparer]::OrdinalIgnoreCase)
    $pending = [System.Collections.Generic.Queue[string]]::new()
    $treeCarrier = $null
    # r10 (sol r10 pass 11 A9): ONE walk of the tree, each node read once and charged to the INNERMOST assignment (to a variable) whose
    # right-hand side holds it. A nested assignment's own target variable lies inside the outer right-hand side, so it is read there as a
    # variable the outer one depends on, and the nested assignment's sources reach the outer one through it (a superset of the old answer,
    # which read every nested node again for each enclosing assignment: n nested levels cost n(n+1)/2).
    $open = [System.Collections.Generic.List[object]]::new()
    $reads = [System.Collections.Generic.List[object]]::new()
    foreach ($n in @($Root.FindAll({ param($x)
            $x -is [System.Management.Automation.Language.VariableExpressionAst] -or $x -is [System.Management.Automation.Language.TypeExpressionAst] -or
            $x -is [System.Management.Automation.Language.TypeConstraintAst] -or $x -is [System.Management.Automation.Language.CommandAst] -or
            $x -is [System.Management.Automation.Language.AssignmentStatementAst] }, $true))) {
        $start = $n.Extent.StartOffset
        while ($open.Count -gt 0 -and $start -ge $open[$open.Count - 1].end) { $open.RemoveAt($open.Count - 1) }
        # The innermost open right-hand side that holds the node (a node of a nested assignment's left side is in the enclosing one).
        $owner = $null
        for ($i = $open.Count - 1; $i -ge 0; $i--) { if ($start -ge $open[$i].start -and $start -lt $open[$i].end) { $owner = $open[$i]; break } }
        if ($n -is [System.Management.Automation.Language.AssignmentStatementAst]) {
            $left = Get-AssignmentTarget $n.Left
            if ($left -is [System.Management.Automation.Language.VariableExpressionAst]) {
                $open.Add(@{ start = $n.Right.Extent.StartOffset; end = $n.Right.Extent.EndOffset; target = [string](Get-VariableName $left).name })
            }
            continue
        }
        if ($null -ne $owner) { $reads.Add(@{ target = $owner.target; x = $n }) }
    }
    foreach ($read in $reads) {
        $target = $read.target
        foreach ($x in @($read.x)) {
                $script:scanCost.sessionChainWork++
                $direct = $false
                if ($x -is [System.Management.Automation.Language.TypeExpressionAst] -or $x -is [System.Management.Automation.Language.TypeConstraintAst]) {
                    $direct = (Get-TypeNameText $x.TypeName) -match $script:sessionCarrierTypePattern
                }
                elseif ($x -is [System.Management.Automation.Language.CommandAst]) {
                    $direct = @(Get-ResolvedCommandNames $x | Where-Object { $script:sessionCarrierCommands -contains $_ }).Count -gt 0
                }
                elseif ($x.VariablePath.UserPath -match '^(?i:variable):') { $direct = $true }
                else {
                    $source = (Get-VariableName $x).name
                    if ($script:sessionRootVariables -icontains $source) { $direct = $true }
                    elseif ($script:engineInputVariables -icontains $source) {
                        if ($null -eq $treeCarrier) { $treeCarrier = [bool](Test-TreeNamesSessionCarrier $Root) }
                        $direct = $treeCarrier
                    }
                    else {
                        if (-not $readers.ContainsKey($source)) { $readers[$source] = [System.Collections.Generic.List[string]]::new() }
                        $readers[$source].Add([string]$target)
                    }
                }
                if ($direct -and $carriers.Add([string]$target)) { $pending.Enqueue([string]$target) }
        }
    }
    while ($pending.Count -gt 0) {
        $name = $pending.Dequeue()
        $next = $null
        if (-not $readers.TryGetValue($name, [ref]$next)) { continue }
        foreach ($reader in $next) { $script:scanCost.sessionChainWork++; if ($carriers.Add($reader)) { $pending.Enqueue($reader) } }
    }
    $script:sessionCarrierVariables[$Root] = $carriers
    return , $carriers
}

function Get-VariableParameterSpellings([string]$CommandName) {
    # The names and aliases of every parameter ending in 'Variable' on the command as this session resolves it (Tee-Object
    # -Variable, Invoke-WebRequest -SessionVariable, the common -OutVariable ...), so a prefix is read against the command's OWN
    # parameter set: PowerShell binds any prefix unique for that command (`Tee-Object -Va`, `Invoke-WebRequest -Ses`, opus r8 B2).
    # Empty when the name does not resolve to a cmdlet or function here. Module auto-loading is off, so no module is imported.
    $key = $CommandName.ToLowerInvariant()
    if (-not $script:variableParameterSpellings.ContainsKey($key)) {
        $spellings = [System.Collections.Generic.List[string]]::new()
        $PSModuleAutoLoadingPreference = 'None'
        $info = Get-Command -Name $CommandName -ErrorAction SilentlyContinue | Select-Object -First 1
        if ($null -ne $info -and [string]$info.CommandType -eq 'Alias') { $info = $info.ResolvedCommand }
        if ($null -ne $info -and @('Cmdlet', 'Function', 'Filter') -contains [string]$info.CommandType -and $null -ne $info.Parameters) {
            foreach ($parameter in @($info.Parameters.Values)) {
                if ($parameter.Name -notmatch 'Variable$') { continue }
                $spellings.Add($parameter.Name)
                foreach ($alias in @($parameter.Aliases)) { $spellings.Add($alias) }
            }
        }
        $script:variableParameterSpellings[$key] = $spellings.ToArray()
    }
    return $script:variableParameterSpellings[$key]
}

$script:routeCommandShapes = [System.Collections.Generic.Dictionary[object, object]]::new([System.Collections.Generic.ReferenceEqualityComparer]::Instance)

function Get-RouteCommandShape($Command) {
    # r14 (sol r14 pass 1 A1): the name-independent part of what Get-VariableRouteBinding reads at one command, read once per node:
    # binders = its variable-binding parameters (-OutVariable, -ErrorVariable..., and the command's own: spelling, the constant name it
    # gives or $null, ownBinds), and checked = its operands that are not plain strings (the only ones the operand loop reads past its first
    # test). A name's proof then costs one step per binder and per checked operand, however many literal operands the command lists.
    $shape = $null
    if ($script:routeCommandShapes.TryGetValue($Command, [ref]$shape)) { return $shape }
    $binders = [System.Collections.Generic.List[object]]::new()
    $checked = [System.Collections.Generic.List[object]]::new()
    $elements = $Command.CommandElements
    # r10: a command is read as every name it resolves to through the source's own aliases (`Set-Alias T Tee-Object; T -Va x`).
    $ownSpellings = @(foreach ($resolvedName in @(Get-ResolvedCommandNames $Command)) { Get-VariableParameterSpellings $resolvedName })
    for ($i = 1; $i -lt $elements.Count; $i++) {
        $element = $elements[$i]
        $script:scanCost.routeChars++
        if ($element -isnot [System.Management.Automation.Language.CommandParameterAst]) { continue }
        $spelling = $element.ParameterName
        # r9 (opus r8 B2): a prefix the command's own parameter set binds to one of its variable parameters counts at any length.
        $ownBinds = @($ownSpellings | Where-Object { $_.StartsWith($spelling, [StringComparison]::OrdinalIgnoreCase) }).Count -gt 0
        $binds = $ownBinds -or @($script:variableParameterTable | Where-Object {
            $spelling -ieq $_.Alias -or ($spelling.Length -ge $_.Min -and $_.Full.StartsWith($spelling, [StringComparison]::OrdinalIgnoreCase))
        }).Count -gt 0
        if (-not $binds) { continue }
        $value = $element.Argument
        if ($null -eq $value -and $i + 1 -lt $elements.Count -and $elements[$i + 1] -isnot [System.Management.Automation.Language.CommandParameterAst]) { $value = $elements[$i + 1] }
        $constant = if ($null -ne $value) { Get-ConstantString $value } else { $null }
        $binders.Add(@{ spelling = $spelling; constant = $constant; ownBinds = $ownBinds })
    }
    foreach ($element in @($elements | Select-Object -Skip 1)) {
        $operandRoot = if ($element -is [System.Management.Automation.Language.CommandParameterAst]) { $element.Argument } else { $element }
        if ($null -eq $operandRoot) { continue }
        foreach ($operand in @(Expand-Operands $operandRoot)) {
            $script:scanCost.routeChars++
            $plain = Get-UnwrappedOperand $operand
            if ($plain -is [System.Management.Automation.Language.StringConstantExpressionAst] -or $plain -is [System.Management.Automation.Language.ExpandableStringExpressionAst]) { continue }
            $checked.Add($operand)
        }
    }
    $shape = @{ binders = $binders; checked = $checked }
    $script:routeCommandShapes[$Command] = $shape
    return $shape
}

function Get-VariableRouteBinding($Root, [string]$Name, [switch]$SkipEscape, $Nodes = $null) {
    # r2 (r1 pass 3 A10): -Nodes (Get-RouteCandidates) reads only those nodes, in tree order, in place of the two whole-tree walks.
    # '' when nothing in $Root can bind the variable $Name by a route other than the assignments, parameters, loop variables,
    # multi-target assignments, [ref] and data sections the callers model themselves; otherwise a short description of the first
    # route that could. Routes: a variable parameter (-OutVariable and its relatives, Tee-Object -Variable, -SessionVariable, by name,
    # alias or any prefix the command's own parameter set accepts); Set- / New- / Remove- / Clear- / Get-Variable (a name the scan
    # cannot read, a wildcard that matches, or no name at all counts); the variable: drive; and the session-state API
    # ($ExecutionContext, .SessionState, .SessionStateProxy, .PSVariable, [psvariable]), which reaches a variable by a name the scan
    # never sees. Shared by $PSScriptRoot (an extractor input), $PSDefaultParameterValues and an R5 receiver.
    # -OutVariable / -ErrorVariable / -WarningVariable / -InformationVariable / -PipelineVariable by name, alias or unique prefix
    # (-OutV, -ErrorV, -ev). A one-letter prefix of a native tool's switch (`git cat-file -e`) is not one of them, so the
    # shortest prefix read is the shortest unique among the common parameters; -p is read only when it names the variable.
    # The table is $script:variableParameterTable (below), shared with the engine-value containment rule (Test-VariableParameterElement).
    $variableParameters = $script:variableParameterTable
    # r10 (sol r9, catalogue S-06): an alias the source defines and the scan cannot resolve may run any command, so it may bind $Name.
    $aliasContext = Get-AliasContext $Root
    if ($aliasContext.problem) { return "an alias the scan cannot resolve ($($aliasContext.problem)), which may run a command that binds $Name" }
    # ATTR3-SCAN-UNBOUNDED-SOUNDNESS-1 E5: an Import-Module whose -Prefix the scan cannot read may rename any command into a variable cmdlet.
    # r14 (sol r14 pass 2 A5): read FIRST (once per tree, cached), like the alias problem: it answers every name, so a tree whose census is
    # global for it no longer walks every node for each of n names before reaching it.
    $earlyPrefixes = Get-CommandPrefixes $Root
    if ($earlyPrefixes.problem) { return "an Import-Module that $($earlyPrefixes.problem) may rename a command into one that binds $Name" }
    $commandNodes = if ($null -ne $Nodes) { @($Nodes | Where-Object { $_ -is [System.Management.Automation.Language.CommandAst] }) } else { @($Root.FindAll({ param($x) $x -is [System.Management.Automation.Language.CommandAst] }, $true)) }
    # r14 (sol r14 pass 1 A2): the name patterns this proof compares, counted across ALL its nodes: past $script:routeInfixLimit the route
    # is unreadable (fail closed), so a direct proof (root, defaults) over 65 one-pattern commands is bounded as the engine census is.
    $compared = 0
    foreach ($command in $commandNodes) {
        $script:scanCost.routeNodes++
        # r14 (sol r14 pass 1 A1): the variable-binding parameters of each command are read once per node (Get-RouteCommandShape), so a
        # name's proof walks only them, not every element of the command.
        foreach ($binder in (Get-RouteCommandShape $command).binders) {
            $script:scanCost.routeChars++
            if ($null -ne $binder.constant) {
                if (($binder.constant.TrimStart('+') -replace '^[A-Za-z]+:', '') -ieq $Name) { return "-$($binder.spelling) $Name" }
            } elseif ($binder.ownBinds -or $binder.spelling.Length -gt 1) {
                return "-$($binder.spelling) with a variable name the scan cannot read as a string constant"
            }
        }
    }
    $allNodes = if ($null -ne $Nodes) { @($Nodes) } else { @($Root.FindAll({ param($x) $true }, $true)) }
    foreach ($n in $allNodes) {
        $script:scanCost.routeNodes++
        if ($n -is [System.Management.Automation.Language.CommandAst]) {
            # A route built from constants ('vari' + 'able:PSScriptRoot') has no string node of its own; a plain string is read below.
            $resolvedNames = @(Get-ResolvedCommandNames $n)
            $isItemCommand = @($resolvedNames | Where-Object { $script:itemCommands -contains $_ }).Count -gt 0
            $renameName = @($resolvedNames | Where-Object { @('rename-item', 'rni', 'ren', 'move-item', 'mi', 'move', 'mv', 'copy-item', 'cpi', 'copy', 'cp') -contains $_ }) | Select-Object -First 1
            # r9 adversary A1: a rename, move or copy on the variable: drive makes its NEW name a variable (`Rename-Item variable:x
            # PSScriptRoot`), so the tail of the route is not the only name it binds. An operand naming the variable next to a route or
            # a source the scan cannot read (an operand, or pipeline input), a route next to an operand the scan cannot read, or an
            # operand built only from literals the scan cannot reduce, binds it (the same reading Get-ShadowKind gives function:).
            if ($null -ne $renameName) {
                $routed = $false; $named = $false; $unreadable = $false; $fixedButUnread = $false
                if ($n.Parent -is [System.Management.Automation.Language.PipelineAst] -and (Get-ChildPosition $n.Parent.PipelineElements $n) -gt 0) { $unreadable = $true }
                foreach ($element in @($n.CommandElements | Select-Object -Skip 1)) {
                    $operandRoot = if ($element -is [System.Management.Automation.Language.CommandParameterAst]) { $element.Argument } else { $element }
                    if ($null -eq $operandRoot) { continue }
                    foreach ($operand in @(Expand-Operands $operandRoot)) {
                        $constant = Get-ConstantString $operand
                        if ($null -eq $constant) {
                            if (Test-DataLiteralOperand $operand) { continue }
                            $unreadable = $true
                            # Fixed by the source text but unreadable here: it fails closed when its literal fragments, put together, can
                            # spell the drive or the variable's name ('vari' + 'able:x', ('PSScript', 'Root') -join '').
                            # r15 (sol r14 pass 3 A5 sibling :2058): the fragments are read only from an operand built from literals, which holds
                            # no command, so a nested operand chain is not re-walked per command.
                            if (Test-BuiltFromLiteralsOnly $operand) {
                                $fragments = -join @($operand.FindAll({ param($x) $x -is [System.Management.Automation.Language.StringConstantExpressionAst] }, $true) | ForEach-Object { [string]$_.Value })
                                if ($fragments -match '(?i)variable' -or $fragments.IndexOf($Name, [StringComparison]::OrdinalIgnoreCase) -ge 0) { $fixedButUnread = $true }
                            }
                            continue
                        }
                        if ($constant -match $script:variableRoute) { $routed = $true }
                        # A function: / alias: path names a command, never a variable.
                        elseif ($constant -notmatch $script:providerRoutePattern -and (Test-NameMatchesPattern $Name ($constant -replace '^[A-Za-z]+:', ''))) { $named = $true }
                    }
                }
                if ($fixedButUnread -or ($routed -and ($named -or $unreadable)) -or ($named -and $unreadable)) {
                    return "$renameName on the variable: drive (a new name that is, or could be, $Name)"
                }
            }
            # r14 (sol r14 pass 1 A1): only the operands that are not plain strings are read here (a plain string node is read by the
            # string branch below); they are listed once per command (Get-RouteCommandShape), so a name's proof does not walk n literals.
            foreach ($operand in (Get-RouteCommandShape $n).checked) {
                    $script:scanCost.routeChars++
                    $constant = Get-ConstantString $operand
                    if ($null -ne $constant -and $constant -match $script:variableRoute) {
                        $reducedRest = Get-ProviderLeaf $Matches[1]
                        if (Test-VariableTailReaches $reducedRest $Name) { return 'the variable: drive' }
                        # r17 (sol r17 pass 2 A4 sibling): a route that may reach the name is charged as a variable command's pattern is.
                        if (Test-PatternMayReachName $reducedRest $Name) {
                            $compared++
                            if ($compared -gt $script:routeInfixLimit) { return "more than $($script:routeInfixLimit) variable name patterns (they may reach $Name)" }
                        }
                    }
                    # An item command's path built only from literals the scan cannot reduce (a cast over a comma list, a -join) is
                    # decided by the source text but unreadable here: it could name variable:<the variable>, so it fails closed.
                    # Only when its literal fragments, put together, can spell the drive name ('vari', 'able:' in any order of joining).
                    if ($isItemCommand -and $null -eq $constant -and (Test-BuiltFromLiteralsOnly $operand) -and -not (Test-DataLiteralOperand $operand) -and
                        (-join @($operand.FindAll({ param($x) $x -is [System.Management.Automation.Language.StringConstantExpressionAst] }, $true) | ForEach-Object { [string]$_.Value })) -match '(?i)variable') {
                        return 'the variable: drive (an item command path the scan cannot read as a string constant)'
                    }
            }
            $commandName = @($resolvedNames | Where-Object { $script:variableCommands -contains $_ }) | Select-Object -First 1
            if ($null -eq $commandName) { continue }
            # r9: Get-Variable hands back the variable object itself (`(Get-Variable r).Value = ...`), and -Include selects by wildcard;
            # a variable command with no name argument at all reaches every variable.
            $nameArguments = [System.Collections.Generic.List[object]]::new()
            foreach ($argument in (Get-AliasNameArguments $n 'Set-Variable')) { $nameArguments.Add($argument) }
            foreach ($argument in (Get-NamedArguments $n @('Include') 'Get-Variable')) { if ($null -ne $argument) { $nameArguments.Add($argument) } }
            if ($nameArguments.Count -eq 0) { return "$commandName with no variable name (it reaches every variable)" }
            # r14 (sol r13 pass 3 A2): the width rule of the census (Get-ConstantVariableCommandNames) holds in this proof too, so the root
            # and defaults proofs, which call it directly, fail closed as the engine census does: a variable command listing more than
            # $script:routeInfixLimit name patterns may reach any name, and its patterns are not compared one by one.
            $patternCount = 0
            foreach ($argument in $nameArguments) { $patternCount += @(Expand-Operands $argument).Count }
            if ($patternCount -gt $script:routeInfixLimit) { return "$commandName with more than $($script:routeInfixLimit) name patterns (it may reach $Name)" }
            foreach ($argument in $nameArguments) {
                foreach ($operand in @(Expand-Operands $argument)) {
                    # r13 pass 1 A4: each name pattern compared is charged, not only the command that lists it.
                    $script:scanCost.routeChars++
                    $constant = Get-ConstantString $operand
                    if ($null -eq $constant) { return "$commandName with a variable name the scan cannot read as a string constant" }
                    $bare = $constant -replace '^[A-Za-z]+:', ''
                    # r14 (sol r14 pass 1 A2): and across commands, past the cap in all the route is unreadable (fail closed). Counted as
                    # the census buckets count for this name (Test-PatternMayReachName): a pattern the census cannot file, or a filed one
                    # whose head, tail or infix run $Name has; an exact name is never counted (regress-8058cc50 p5a2: n exact
                    # `Set-Variable -Name unrelated<i>` made the root and defaults proofs fail closed).
                    if (Test-PatternMayReachName $bare $Name) {
                        $compared++
                        if ($compared -gt $script:routeInfixLimit) { return "more than $($script:routeInfixLimit) variable name patterns (they may reach $Name)" }
                    }
                    if (Test-NameMatchesPattern $Name $bare) { return "$commandName naming $Name" }
                }
            }
        }
        elseif ($n -is [System.Management.Automation.Language.StringConstantExpressionAst] -or $n -is [System.Management.Automation.Language.ExpandableStringExpressionAst]) {
            if (([string]$n.Value) -match $script:variableRoute) {
                # variable:local:PSScriptRoot / variable:\script:PSScriptRoot: the drive takes its own scope qualifier.
                # './PSScriptRoot', '.\PSScriptRoot' and '\\PSScriptRoot' name it too (Get-ProviderLeaf).
                $rest = Get-ProviderLeaf $Matches[1]
                if (Test-VariableTailReaches $rest $Name) { return 'the variable: drive' }
                # r17 (sol r17 pass 2 A4): a route string whose pattern may reach the name (it shares the name's head, tail or an infix run)
                # is compared, so it is charged against the same budget as a variable command's pattern: past $script:routeInfixLimit the
                # route is unreadable (fail closed), as the indexed census is.
                if (Test-PatternMayReachName $rest $Name) {
                    $compared++
                    if ($compared -gt $script:routeInfixLimit) { return "more than $($script:routeInfixLimit) variable name patterns (they may reach $Name)" }
                }
            }
            # r11 adversary pass 2 (A2): reflection reaches a member by a string (.PSObject.Properties['SessionState'], .Methods['GetVariableValue']).
            if ($script:sessionMemberNames -icontains ([string]$n.Value).Trim()) { return "a string naming the session-state API ('$($n.Value)'), which reflection reaches by name" }
        }
        elseif ($n -is [System.Management.Automation.Language.BinaryExpressionAst]) {
            $folded = Get-ConstantString $n
            if ($null -ne $folded -and $script:sessionMemberNames -icontains $folded.Trim()) { return "a string built from literals naming the session-state API ('$folded'), which reflection reaches by name" }
        }
        elseif ($n -is [System.Management.Automation.Language.VariableExpressionAst]) {
            if ($n.VariablePath.UserPath -match '^(?i:variable):(.*)$') {
                $driveRest = Get-ProviderLeaf $Matches[1]
                if (Test-VariableTailReaches $driveRest $Name) { return 'the variable: drive' }
                # r17 (sol r17 pass 2 A4 sibling): a ${variable:...} read that may reach the name is charged as a route string is.
                if (Test-PatternMayReachName $driveRest $Name) {
                    $compared++
                    if ($compared -gt $script:routeInfixLimit) { return "more than $($script:routeInfixLimit) variable name patterns (they may reach $Name)" }
                }
            }
            if ((Get-ProviderLeaf $n.VariablePath.UserPath) -ieq 'ExecutionContext') { return 'the session-state API ($ExecutionContext)' }
        }
        elseif ($n -is [System.Management.Automation.Language.MemberExpressionAst]) {
            # r10 adversary A3: a quoted member name is read by its parsed value ("GetVariab`leValue" is GetVariableValue).
            # r11 (Dot B11, r10 adversary A1): so is a member name built from literals (.('GetVariableValue'), .('Session'+'State')).
            $memberName = Get-MemberNameValue $n.Member
            if ($null -eq $memberName) {
                # A member name the scan cannot fold may be any of them, on a receiver that may be the session itself.
                if (Test-MemberReceiverMayBeSession $n $Root) { return "a member name the scan cannot read as a string constant ($(Get-AstSnippet $n.Member 160)), on a receiver that may reach the session-state API" }
                continue
            }
            # r9 adversary A3: $PSCmdlet.GetVariableValue(<name>) hands back a variable's value (the defaults dictionary itself) by a name.
            # r11: .InvokeCommand runs a script or resolves a command in the caller's session (InvokeScript, GetCommand).
            if ($script:sessionMemberNames -icontains $memberName) { return "the session-state API (.$memberName)" }
        }
        elseif ($n -is [System.Management.Automation.Language.TypeExpressionAst] -or $n -is [System.Management.Automation.Language.TypeConstraintAst]) {
            if ((Get-TypeNameText $n.TypeName) -match '(?i)(^|\.)(psvariable|SessionState|SessionStateProxy|PSVariableIntrinsics)$') { return "the session-state API ([$((Get-TypeNameText $n.TypeName))])" }
        }
    }
    # E3: an engine value that escapes its containment anywhere in this tree is a route this scan cannot follow (checked last, so every
    # route above keeps its own reason).
    if (-not $SkipEscape) {
        $escape = Get-EngineValueEscape $Root
        if ($escape) { return $escape }
    }
    return ''
}

# ---- ENGINE-VALUE CONTAINMENT (ATTR3-SCAN-UNBOUNDED-SOUNDNESS-1) ----
# The receiver test above follows only plain '=' chains and a fixed list of carrier commands, and a value tested in place was
# assumed to hand nothing on. Instead, every origin of an engine value (a session root, a carrier command, a function: / alias: /
# variable: item or content read, ${function:X}, a .Module or .ScriptBlock member) must be CONTAINED in one of the shapes S1-S4
# (Get-EngineFlow); any other use is an ESCAPE, and an escape anywhere in a tree is a route (Get-VariableRouteBinding) for every
# variable there. Runtime code (E4) is an escape without an origin. The rule never accepts what the base refused (see the header).
$script:engineDataMembers = @('Definition', 'ParameterSetName', 'Source')
$script:engineItemCommands = @('get-item', 'gi', 'get-childitem', 'gci', 'ls', 'dir', 'get-content', 'gc', 'cat', 'type', 'get-itemproperty', 'gp',
                               'get-itempropertyvalue', 'gpv')
$script:engineDrivePattern = '^\s*(?:[A-Za-z0-9_.]+\\)?(?:function|alias|variable)::?'
$script:engineRuntimeCommands = @('invoke-expression', 'iex')
$script:engineBlockCommands = @('invoke-command', 'icm', 'start-job', 'sajb', 'start-threadjob')
$script:engineRuntimeMembers = @('InvokeScript', 'NewScriptBlock', 'Invoke', 'InvokeReturnAsIs', 'NewBoundScriptBlock')
$script:engineReflectionMembers = @('InvokeMember', 'GetProperty', 'GetMethod', 'GetField')
# r2 (r1 pass 3 A6): the partial namespace ([Management.Automation.ScriptBlock]) resolves to the same type (Test-ScriptBlockTypeName also
# asks the type itself).
$script:engineScriptBlockTypePattern = '(?i)^((System\.)?Management\.Automation\.)?scriptblock(\[\])?$'
# r2 (r1 pass 3 A12): no reduced value (a literal, a '+', a -f format) is longer than this; past it the operand has no value.
$script:reducedLengthLimit = 4096
# r2 (r1 pass 3 A2, A5): the commands that write an item, so on the function: drive they define (or replace) a function.
$script:engineItemWriteCommands = @('set-item', 'si', 'new-item', 'ni', 'copy-item', 'cpi', 'copy', 'cp', 'move-item', 'mi', 'move', 'mv',
                                    'rename-item', 'rni', 'ren', 'set-content', 'sc', 'add-content', 'ac')
# r11 (sol r10 pass 12 A1): the commands that remove or clear an item, so on the function: drive the name runs the session command again.
$script:engineItemRemoveCommands = @('remove-item', 'ri', 'rm', 'del', 'erase', 'rd', 'rmdir', 'clear-item', 'cli', 'clear-content', 'clc')
$script:bindingProofMemo = [System.Collections.Generic.Dictionary[object, object]]::new([System.Collections.Generic.ReferenceEqualityComparer]::Instance)
$script:bindingClosureMemo = [System.Collections.Generic.Dictionary[object, object]]::new([System.Collections.Generic.ReferenceEqualityComparer]::Instance)
$script:providerFunctionWrites = [System.Collections.Generic.Dictionary[object, object]]::new([System.Collections.Generic.ReferenceEqualityComparer]::Instance)
$script:mergedPrefixes = [System.Collections.Generic.Dictionary[object, object]]::new([System.Collections.Generic.ReferenceEqualityComparer]::Instance)
$script:censusModulePrefixes = @()
$script:censusModuleIndex = $null
$script:censusModuleIndexFor = $null
$script:namedBlockFunctionDefinitions = [System.Collections.Generic.Dictionary[object, object]]::new([System.Collections.Generic.ReferenceEqualityComparer]::Instance)

function Get-NamedBlockFunctionDefinitions($Top) {
    # r14 (sol r13 pass 3 A4 = pass 2 A3): every function definition of tree $Top that is a DIRECT statement of a named block (the file's,
    # or a function's begin/process/end block), by bare name, in tree order; one walk per tree, cached. The S2 recipient lookup reads it.
    $index = $null
    if ($script:namedBlockFunctionDefinitions.TryGetValue($Top, [ref]$index)) { return , $index }
    $index = [System.Collections.Generic.Dictionary[string, object]]::new([StringComparer]::OrdinalIgnoreCase)
    foreach ($definition in @($Top.FindAll({ param($x) $x -is [System.Management.Automation.Language.FunctionDefinitionAst] -and $x.Parent -is [System.Management.Automation.Language.NamedBlockAst] }, $true))) {
        $script:scanCost.treeWalkWork++
        # r15 (sol r14 pass 3 A2): a `function private:X` is visible only in the scope that defines it, so a call in a nested function (or
        # script block) runs the session command X instead. Visibility is not proven from the text here, so a private definition is never
        # an S2 recipient (fail closed, also for a call in its own scope).
        if ($definition.Name -match '^(?i)private:') { continue }
        $key = Get-BareCommandName $definition.Name
        if (-not $index.ContainsKey($key)) { $index[$key] = [System.Collections.Generic.List[object]]::new() }
        $index[$key].Add($definition)
    }
    $script:namedBlockFunctionDefinitions[$Top] = $index
    return , $index
}
$script:otherBindingIndexes = [System.Collections.Generic.Dictionary[object, object]]::new([System.Collections.Generic.ReferenceEqualityComparer]::Instance)
$script:engineRouteMemo = [System.Collections.Generic.Dictionary[object, object]]::new([System.Collections.Generic.ReferenceEqualityComparer]::Instance)
$script:definedFunctionNames = [System.Collections.Generic.Dictionary[object, object]]::new([System.Collections.Generic.ReferenceEqualityComparer]::Instance)
$script:reducedMemo = [System.Collections.Generic.Dictionary[object, object]]::new([System.Collections.Generic.ReferenceEqualityComparer]::Instance)
$script:routeCensus = [System.Collections.Generic.Dictionary[object, object]]::new([System.Collections.Generic.ReferenceEqualityComparer]::Instance)
$script:engineEscapes = [System.Collections.Generic.Dictionary[object, object]]::new([System.Collections.Generic.ReferenceEqualityComparer]::Instance)
$script:variableReadIndexes = [System.Collections.Generic.Dictionary[object, object]]::new([System.Collections.Generic.ReferenceEqualityComparer]::Instance)
$script:prefixCache = [System.Collections.Generic.Dictionary[object, object]]::new([System.Collections.Generic.ReferenceEqualityComparer]::Instance)
$script:prefixModuleAsts = @()
$script:s4Void = $null
# r3 (r2 adversary pass 5 A1): the most names one -Prefix peel (Get-UnprefixedNames) may reach; past it the names are unreadable.
$script:prefixPeelLimit = 64
$script:prefixPeelOverflow = $false

$script:treeTopMemo = [System.Collections.Generic.Dictionary[object, object]]::new([System.Collections.Generic.ReferenceEqualityComparer]::Instance)
$script:insideFunctionMemo = [System.Collections.Generic.Dictionary[object, bool]]::new([System.Collections.Generic.ReferenceEqualityComparer]::Instance)

function Get-TreeTop($Ast) {
    # r13 (sol r12 pass 3 A7): the walk up stops at the first ancestor whose top is already known, and every node it passed is filed
    # under that top, so each parent link of a tree is read once: n commands nested n blocks deep cost n links, not n(n+1)/2.
    $node = $Ast
    $walked = $null
    $top = $null
    while ($true) {
        if ($script:treeTopMemo.TryGetValue($node, [ref]$top)) { break }
        if ($null -eq $node.Parent) { $top = $node; break }
        if ($null -eq $walked) { $walked = [System.Collections.Generic.List[object]]::new() }
        $walked.Add($node)
        $script:scanCost.treeWalkWork++
        $node = $node.Parent
    }
    if ($null -ne $walked) { foreach ($passed in $walked) { $script:treeTopMemo[$passed] = $top } }
    return $top
}

$script:treeParameterScopes = [System.Collections.Generic.Dictionary[object, object]]::new([System.Collections.Generic.ReferenceEqualityComparer]::Instance)

function Test-ExtentEncloses($Outer, $Inner) {
    # True when $Outer is a strict ancestor of $Inner in one parsed tree: its extent covers $Inner's (every node of one parse shares the
    # text's offsets, and a tree's extents nest), and it is not $Inner itself.
    return (-not [object]::ReferenceEquals($Outer, $Inner) -and $Outer.Extent.StartOffset -le $Inner.Extent.StartOffset -and
            $Inner.Extent.EndOffset -le $Outer.Extent.EndOffset)
}

function Get-TreeParameterScopes($Top) {
    # r13 pass 1 A5; r14 (sol r13 pass 3 A3 = pass 2 A2): every parameter name a script block or function of tree $Top declares, with the
    # scopes that declare it (the ScriptBlockAst of a param() block, or the FunctionDefinitionAst of `function f($p)`), by one walk, cached
    # per tree.
    $scopes = $null
    if ($script:treeParameterScopes.TryGetValue($Top, [ref]$scopes)) { return , $scopes }
    $scopes = [System.Collections.Generic.Dictionary[string, object]]::new([StringComparer]::OrdinalIgnoreCase)
    foreach ($parameter in @($Top.FindAll({ param($x) $x -is [System.Management.Automation.Language.ParameterAst] }, $true))) {
        $script:scanCost.treeWalkWork++
        $scope = if ($parameter.Parent -is [System.Management.Automation.Language.ParamBlockAst]) { $parameter.Parent.Parent } else { $parameter.Parent }
        $name = (Get-VariableName $parameter.Name).name
        if (-not $scopes.ContainsKey($name)) { $scopes[$name] = [System.Collections.Generic.List[object]]::new() }
        $list = $scopes[$name]
        if ($list.Count -eq 0 -or -not [object]::ReferenceEquals($list[$list.Count - 1], $scope)) { $list.Add($scope) }
    }
    $script:treeParameterScopes[$Top] = $scopes
    return , $scopes
}

function Test-EnclosingParameter($Ast, [string]$Name) {
    # r13 (sol r12 pass 3 A7 sibling): true when a script block or function that encloses $Ast declares a parameter named $Name.
    # r13 pass 1 A5: a name no parameter of the tree declares has no enclosing one: answered from the tree's index (read once per tree).
    # r14 (sol r13 pass 3 A3 = pass 2 A2): a declared name is answered from the scopes that declare it, not by walking $Ast's ancestors:
    # each declaring scope encloses $Ast or not by its extent, so a name declared only by an unrelated function, used n blocks deep, costs
    # one comparison per declaring scope, not n links per distinct name. Past $script:routeInfixLimit declaring scopes for one name the
    # answer is true (fail closed: the destination is not proven), so n declarations of one name next to n uses cannot cost n*n either.
    $scopes = $null
    if (-not (Get-TreeParameterScopes (Get-TreeTop $Ast)).TryGetValue($Name, [ref]$scopes)) { return $false }
    if ($scopes.Count -gt $script:routeInfixLimit) { return $true }
    foreach ($scope in $scopes) {
        $script:scanCost.treeWalkWork++
        if (Test-ExtentEncloses $scope $Ast) { return $true }
    }
    return $false
}

function Test-InsideFunctionDefinition($Ast) {
    # r13 (sol r12 pass 3 A7 sibling): true when a function definition encloses $Ast (strictly). Memoized as Get-TreeTop is: the walk
    # stops at the first ancestor already answered, or at a function definition, and files its answer under every node it passed.
    $walked = [System.Collections.Generic.List[object]]::new()
    $answer = $false
    for ($p = $Ast.Parent; $null -ne $p; $p = $p.Parent) {
        if ($script:insideFunctionMemo.TryGetValue($p, [ref]$answer)) { break }
        $script:scanCost.treeWalkWork++
        if ($p -is [System.Management.Automation.Language.FunctionDefinitionAst]) { $answer = $true; break }
        $walked.Add($p)
    }
    # A node passed on the way is inside a function exactly when the answer is true (the definition, or the answered ancestor, encloses it).
    foreach ($passed in $walked) { $script:insideFunctionMemo[$passed] = $answer }
    return $answer
}

function Get-TreeImportPrefixes($Top, $Map, $Wildcard) {
    # @{ list; problem } for the Import-Module -Prefix values in one tree, cached. Import-Module is recognised through $Map (the tree's
    # aliases) by Resolve-CommandNames, never through Get-ResolvedCommandNames (which reads these prefixes).
    if ($script:prefixCache.ContainsKey($Top)) { return $script:prefixCache[$Top] }
    $entry = Read-TreeImportPrefixes $Top $Map $Wildcard
    $script:prefixCache[$Top] = $entry
    return $entry
}

function Read-TreeImportPrefixes($Top, $Map, $Wildcard) {
    # Get-TreeImportPrefixes without the cache (r2, r1 pass 3 A8: the alias census reads a tree's prefixes with the map it has so far).
    # r2 (r1 pass 3 A17): the values are kept in a set, so n distinct prefixes cost n inserts, not n list scans.
    $entry = @{ list = [System.Collections.Generic.List[string]]::new(); problem = '' }
    $set = [System.Collections.Generic.HashSet[string]]::new([StringComparer]::OrdinalIgnoreCase)
    foreach ($import in @($Top.FindAll({ param($x) $x -is [System.Management.Automation.Language.CommandAst] }, $true))) {
        $name = Get-LiteralCommandName $import
        if ([string]::IsNullOrEmpty($name)) { continue }
        $script:aliasClosureOverflow = $false
        $isImport = @(Resolve-CommandNames $name $Map $Wildcard | Where-Object { @('import-module', 'ipmo') -contains $_ }).Count -gt 0
        # r11 (sol r10 pass 11 A11): a name past the alias closure limit may be Import-Module; its prefixes cannot be read.
        if ($script:aliasClosureOverflow) { $script:aliasClosureOverflow = $false; $entry.problem = "is reached through a name its aliases resolve into more than $($script:aliasClosureLimit) names"; continue }
        if (-not $isImport) { continue }
        if (@($import.CommandElements | Where-Object { $_ -is [System.Management.Automation.Language.VariableExpressionAst] -and $_.Splatted }).Count -gt 0) { $entry.problem = 'splats its arguments'; continue }
        foreach ($operand in (Get-NamedArguments $import @('Prefix') 'Import-Module')) {
            $prefix = Get-SingleConstant $operand
            if ($null -eq $prefix) { $entry.problem = 'names a -Prefix that is not a string constant'; continue }
            if ($prefix.Length -gt 0 -and $set.Add($prefix)) { $entry.list.Add($prefix) }
        }
    }
    return $entry
}

function Get-CommandPrefixes($Ast) {
    # E5: the -Prefix values of the tree that holds $Ast and of every -ModulePath module, and a problem when one cannot be read.
    # r2 (r1 pass 3 A9): every tree's own prefixes are read with that tree's OWN alias context (Get-AliasContext: a module is read with the
    # imported aliases and every alias it defines, function bodies included), so the answer does not depend on which tree asks first.
    # r2 (r1 pass 3 A17): the merged answer is cached per tree and indexed by prefix length (Get-UnprefixedNames).
    # r8 (sol r7 P9-A5/A6): the modules' share of the answer is the same for every tree, so it is read ONCE (Get-ModulePrefixBase: their
    # prefixes, the trie of them, and whether any of their names peels past the limit), and a tree adds only its OWN prefixes to it as an
    # overlay. n sources next to a module of n -Prefix imports no longer rebuild the module's n prefixes n times.
    $top = Get-TreeTop $Ast
    if ($script:mergedPrefixes.ContainsKey($top)) { return $script:mergedPrefixes[$top] }
    $base = Get-ModulePrefixBase
    $context = Get-AliasContext $top
    $own = Get-TreeImportPrefixes $top $context.map $context.wildcard
    $problem = if ($own.problem) { [string]$own.problem } else { [string]$base.problem }
    $isModule = Test-ModuleTree $top
    $ownPrefixes = @(if (-not $isModule) { $own.list | Where-Object { -not $base.set.Contains($_) } })
    $byLength = New-OverlayPrefixIndex $base.index $ownPrefixes
    $count = $base.list.Count + $ownPrefixes.Count
    # r3 (r2 pass 5 A1): every name these trees can hand Get-UnprefixedNames -- each command's literal name and each alias name and
    # target -- is peeled once here, bounded; one that reaches past $script:prefixPeelLimit names makes the prefixes unreadable.
    # The tree's own names are peeled here under this merged index; the modules' names under the modules' index, once (Get-ModulePrefixBase).
    # r9 (sol r7 P9-A6): a module's names are never peeled under another tree's index. Every name Get-UnprefixedNames is handed with
    # THIS index comes from a command in this tree (Resolve-NameThroughContext reads the prefixes of the command's own tree) or from this
    # tree's alias context (the imported module aliases included), and those are the candidates Get-PrefixPeelProblem reads from $top.
    # A module's own commands resolve with the module's index, whose peel is $base.peelProblem. So re-peeling every module tree under each
    # source's own prefixes (once per distinct own-prefix set, n sources x the modules' names) bounded no name the scan resolves.
    if (-not $problem -and $count -gt 0) {
        if (-not $isModule) { $problem = Get-PrefixPeelProblem $top $byLength }
        if (-not $problem) { $problem = $base.peelProblem }
    }
    $merged = @{ count = $count; problem = [string]$problem; byLength = $byLength }
    $script:mergedPrefixes[$top] = $merged
    return $merged
}

$script:modulePrefixBase = $null
$script:modulePrefixBaseFor = $null

function Get-ModulePrefixBase {
    # The -ModulePath modules' -Prefix values read once: set, list (first-seen order), the first problem, the trie of them, and the first
    # module name that peels past the limit under them alone. Rebuilt only if the module list the scan holds is replaced.
    if ($null -ne $script:modulePrefixBase -and [object]::ReferenceEquals($script:modulePrefixBaseFor, $script:prefixModuleAsts)) { return $script:modulePrefixBase }
    $set = [System.Collections.Generic.HashSet[string]]::new([StringComparer]::OrdinalIgnoreCase)
    $list = [System.Collections.Generic.List[string]]::new()
    $problem = ''
    foreach ($tree in @($script:prefixModuleAsts)) {
        $context = Get-AliasContext $tree
        $treeEntry = Get-TreeImportPrefixes $tree $context.map $context.wildcard
        foreach ($p in $treeEntry.list) { $script:scanCost.prefixIndexWork++; if ($set.Add($p)) { $list.Add($p) } }
        if (-not $problem -and $treeEntry.problem) { $problem = [string]$treeEntry.problem }
    }
    $index = New-PrefixLengthIndex $list
    $peelProblem = ''
    if (-not $problem -and $list.Count -gt 0) {
        foreach ($tree in @($script:prefixModuleAsts)) { $peelProblem = Get-PrefixPeelProblem $tree $index; if ($peelProblem) { break } }
    }
    $base = @{ set = $set; list = $list; problem = $problem; index = $index; peelProblem = $peelProblem }
    $script:modulePrefixBase = $base
    $script:modulePrefixBaseFor = $script:prefixModuleAsts
    return $base
}

function Get-PrefixPeelProblem($Tree, $Index) {
    # '' when every name $Tree can hand Get-UnprefixedNames peels within the limit under $Index, else the -Prefix problem naming the first
    # that does not.
    # r10 (sol r9 pass 10 A2): the candidates are exactly the names Resolve-NameThroughContext hands Get-UnprefixedNames with this index:
    # each command's literal name in $Tree resolved through the tree's aliases (Resolve-CommandNames, the session's own aliases included).
    # Every key and target of the tree's alias context used to be a candidate too, and that context holds every imported module alias, so
    # n splice sources next to n imported aliases peeled n x n names. An alias no command of the tree names is never handed with it.
    $context = Get-AliasContext $Tree
    $candidates = [System.Collections.Generic.HashSet[string]]::new([StringComparer]::OrdinalIgnoreCase)
    foreach ($command in @($Tree.FindAll({ param($x) $x -is [System.Management.Automation.Language.CommandAst] }, $true))) {
        $literal = Get-LiteralCommandName $command
        if ([string]::IsNullOrEmpty($literal)) { continue }
        $script:aliasClosureOverflow = $false
        foreach ($resolved in @(Resolve-CommandNames $literal $context.map $context.wildcard)) { [void]$candidates.Add([string]$resolved) }
        # r11 (sol r10 pass 11 A11): a name past the alias closure limit is unreadable, so the tree's prefixes are too.
        if ($script:aliasClosureOverflow) { $script:aliasClosureOverflow = $false; return "names a command '$literal' its aliases resolve into more than $($script:aliasClosureLimit) names" }
    }
    $problem = ''
    foreach ($candidate in $candidates) {
        if ([string]::IsNullOrEmpty($candidate)) { continue }
        $script:scanCost.prefixIndexWork++
        $script:prefixPeelOverflow = $false
        $null = Get-UnprefixedNames @(Get-BareCommandName $candidate) $Index
        if ($script:prefixPeelOverflow) {
            $shown = if ($candidate.Length -gt 60) { $candidate.Substring(0, 60) + '...' } else { $candidate }
            $problem = "names a -Prefix that peels the command name '$shown' into more than $($script:prefixPeelLimit) names"
            break
        }
    }
    $script:prefixPeelOverflow = $false
    return $problem
}

function Get-CensusModuleIndex {
    # The trie of the -ModulePath modules' prefixes as the alias census reads them ($script:censusModulePrefixes), rebuilt only when that
    # list is replaced (the scan assigns it once, after the modules' aliases are read).
    if ($null -eq $script:censusModuleIndex -or -not [object]::ReferenceEquals($script:censusModuleIndexFor, $script:censusModulePrefixes)) {
        $script:censusModuleIndex = New-PrefixLengthIndex @($script:censusModulePrefixes | Where-Object { $_ })
        $script:censusModuleIndexFor = $script:censusModulePrefixes
    }
    return $script:censusModuleIndex
}

function Test-PrefixIndexHasPrefixes($Index) {
    # r11 (sol r10 pass 12 A6): whether a prefix trie (New-PrefixLengthIndex, or an overlay of two) holds any prefix at all.
    if ($null -eq $Index) { return $false }
    if ($Index -isnot [hashtable] -or $Index['kind'] -ne 'prefix-trie') { return (@($Index).Count -gt 0) }
    return (($null -ne $Index.root -and $Index.root.next.Count -gt 0) -or ($null -ne $Index.extra -and $Index.extra.next.Count -gt 0))
}

function New-OverlayPrefixIndex($Base, $Extra) {
    # $Base's trie plus a small trie of $Extra, walked together (Get-UnprefixedNames); $Base itself when there is nothing to add.
    $extraPrefixes = @($Extra | Where-Object { -not [string]::IsNullOrEmpty($_) })
    if ($extraPrefixes.Count -eq 0) { return $Base }
    $own = New-PrefixLengthIndex $extraPrefixes
    return @{ kind = 'prefix-trie'; root = $Base.root; extra = $own.root }
}

function New-PrefixLengthIndex($Prefixes) {
    # r5 (pass 6 A3; was length -> set, r2 r1 pass 3 A17): a character trie of the prefixes. Each edge is one code point of a prefix,
    # upper-cased invariantly (Get-PrefixTrieKey, the per-character form of the old OrdinalIgnoreCase set), and a node marks where a
    # prefix ends. Get-UnprefixedNames matches a name against EVERY prefix by one walk along the name's own characters that stops at the
    # first character no prefix continues with, so n prefixes of lengths 1..n cost a nonmatching name one step, not n substring copies.
    $root = @{ next = [System.Collections.Generic.Dictionary[string, object]]::new([StringComparer]::Ordinal); end = $false }
    foreach ($p in $Prefixes) {
        if ([string]::IsNullOrEmpty($p)) { continue }
        $script:scanCost.prefixIndexWork++
        $node = $root
        for ($at = 0; $at -lt $p.Length; ) {
            $key = Get-PrefixTrieKey $p $at
            $at += $key.Length
            $child = $null
            if (-not $node.next.TryGetValue($key, [ref]$child)) {
                $child = @{ next = [System.Collections.Generic.Dictionary[string, object]]::new([StringComparer]::Ordinal); end = $false }
                $node.next[$key] = $child
            }
            $node = $child
        }
        $node.end = $true
    }
    return @{ kind = 'prefix-trie'; root = $root; extra = $null }
}

function Get-PrefixTrieKey([string]$Text, [int]$At) {
    # The code point of $Text at $At (a surrogate pair is one), upper-cased invariantly; its Length is how far it advances in $Text.
    $width = if ([char]::IsHighSurrogate($Text[$At]) -and $At + 1 -lt $Text.Length -and [char]::IsLowSurrogate($Text[$At + 1])) { 2 } else { 1 }
    # r5 (pass 7 A8): the upper-cased form is the key only when OrdinalIgnoreCase itself calls the two equal; U+017F (long s) upper-cases
    # to 'S' but OrdinalIgnoreCase keeps them apart, so it stays its own key and the trie matches exactly what the old set matched.
    $original = $Text.Substring($At, $width)
    $upper = $original.ToUpperInvariant()
    if ([string]::Equals($original, $upper, [StringComparison]::OrdinalIgnoreCase)) { return $upper }
    return $original
}

function Get-UnprefixedNames([string[]]$Names, $Prefixes) {
    # Every name a chain of -Prefix renames maps $Names back to (Verb-PNoun -> Verb-Noun, PName -> Name), $Names included.
    # r2 (r1 pass 3 A17): $Prefixes is a length index (New-PrefixLengthIndex; a plain list is indexed here), and each name is checked by
    # its own leading substrings, one set lookup per length, so a name that matches no prefix costs its length, not the prefix count.
    # r3 (r2 pass 5 A1): a peel only ever removes text right after the first '-' (or at the start), so every name a chain reaches is the
    # head of the name plus a SUFFIX of it: the walk is over offsets into the original name, and no intermediate name is copied to be
    # peeled again. Past $script:prefixPeelLimit names from one original the walk stops and sets $script:prefixPeelOverflow; Get-CommandPrefixes turns that
    # into the -Prefix problem for every name in its trees, and Get-EngineRuntimeSite into runtime code for a reduced name.
    $index = if ($Prefixes -is [hashtable] -and $Prefixes['kind'] -eq 'prefix-trie') { $Prefixes } else { New-PrefixLengthIndex @($Prefixes) }
    $seen = [System.Collections.Generic.HashSet[string]]::new([StringComparer]::OrdinalIgnoreCase)
    foreach ($original in $Names) {
        if (-not $seen.Add($original) -or [string]::IsNullOrEmpty($original)) { continue }
        $dash = $original.IndexOf('-')
        # r5 (pass 7 A7): a -Prefix is put before the noun of a Verb-Noun command, but before the WHOLE name of a dashless one, and a
        # prefix may itself hold a dash (`-Prefix 'Review-'` makes Review-ReadFixture of the dashless alias ReadFixture). So a dashed name
        # is peeled after its first dash AND from its start; the peel limit counts both walks together.
        # r8 (sol r7 P9-A4): the limit counts DISTINCT names. The two walks of a dashed name (after its first dash, from its start) can reach
        # the same name ('X-X-Date' is both 'X-' + 'X-Date' and 'X-Date' + ...), and counting each visit refused a name that reaches few.
        $distinct = [System.Collections.Generic.HashSet[string]]::new([StringComparer]::OrdinalIgnoreCase)
        # r10 (sol r9 pass 10 A4): ONE closure over both rename rules, never a start walk of a dashed name whatever is left. PowerShell
        # (ModuleCmdletBase.AddPrefixToCommandName, pinned by test_r10_a4_the_forward_rename_rule_is_what_powershell_does) puts a prefix
        # after the first dash of a name whose first dash is past its first character (Verb-Noun), and before the whole name otherwise
        # (no dash, or a leading dash). So a whole-name peel is a step back only when what is left does not split. Every name the closure
        # reaches is one of three forms, kept as offsets into the original so no name is copied to be peeled again:
        #   (i)   Head-Tail[k..]  -- a peel after the first dash (the original's head kept), k from the dash walk;
        #   (ii)  -Tail[k..]      -- a whole-name peel of the prefix Head from a form (i) name (what is left starts with its dash);
        #   (iii) Original[j..]   -- a whole-name peel that leaves a suffix with no dash past its first character.
        # Forms (i) are read by the dash walk; (ii) and (iii) by whole-name walks from the trie state after Head, after Head-, and after -
        # (each read once per original), so a dashed name of 65 X under -Prefix X reaches no 'XX...X-Date' (A4 verbatim), while
        # X-X-Date under -Prefix X- still reaches X-Date and Date.
        $length = $original.Length
        $nextDash = [int[]]::new($length + 1)
        $nextDash[$length] = $length
        for ($i = $length - 1; $i -ge 0; $i--) { $nextDash[$i] = if ($original[$i] -eq [char]'-') { $i } else { $nextDash[$i + 1] } }
        $limit = $script:prefixPeelLimit
        $wholeOffsets = [System.Collections.Generic.Queue[int]]::new()
        $wholeReached = [System.Collections.Generic.HashSet[int]]::new()
        if ($dash -gt 0) {
            $tailStart = $dash + 1
            $dashOffsets = [System.Collections.Generic.List[int]]::new()
            $dashReached = [System.Collections.Generic.HashSet[int]]::new()
            $pending = [System.Collections.Generic.Queue[int]]::new()
            $pending.Enqueue($tailStart)
            while ($pending.Count -gt 0) {
                $at = $pending.Dequeue()
                if (-not $dashReached.Add($at)) { continue }
                $dashOffsets.Add($at)
                if ($at -gt $tailStart) {
                    # The limit is per ORIGINAL name, the unit Get-CommandPrefixes checks. r9: the original is one of the limit's names
                    # (63 peeled names and the original bind, 64 do not); a peel always shortens the name, so it is never the original.
                    $peeled = ($original.Substring(0, $tailStart) + $original.Substring($at)).ToLowerInvariant()
                    [void]$seen.Add($peeled)
                    if ($distinct.Add($peeled) -and $distinct.Count + 1 -gt $limit) { $script:prefixPeelOverflow = $true; return @($seen) }
                }
                # r10 (sol r10 pass 11 A1): an after-dash peel may take the whole noun: `function Get- { 1 }` imported with -Prefix X is
                # Get-X, so Get-X peels back to Get- (-AllowEmptyRest). Only a whole-name peel must leave a name.
                foreach ($end in (Get-PrefixWalk $index $original $at $length $index.root $index.extra -AllowEmptyRest).ends) { $pending.Enqueue($end) }
            }
            # Whole-name peels of the form (i) names: the trie state after Head (a prefix ending there leaves '-' + Tail[k..], form ii)
            # and after Head- (a prefix ending at or past it leaves a suffix of the original, form iii when it does not split).
            $afterHead = Get-PrefixWalk $index $original 0 $dash $index.root $index.extra
            $dashLed = [System.Collections.Generic.List[int]]::new()
            if ($afterHead.endsAtStop) { foreach ($at in $dashOffsets) { $dashLed.Add($at) } }
            $afterHeadDash = if ($null -ne $afterHead.node -or $null -ne $afterHead.extra) { Get-PrefixWalk $index $original $dash $tailStart $afterHead.node $afterHead.extra } else { $null }
            if ($null -ne $afterHeadDash -and ($null -ne $afterHeadDash.node -or $null -ne $afterHeadDash.extra)) {
                foreach ($at in $dashOffsets) {
                    $ends = @(if ($afterHeadDash.endsAtStop) { $at }) + @((Get-PrefixWalk $index $original $at $length $afterHeadDash.node $afterHeadDash.extra).ends)
                    foreach ($end in $ends) { if ($end -lt $length -and ($nextDash[$end] -eq $length -or $nextDash[$end] -eq $end)) { $wholeOffsets.Enqueue($end) } }
                }
            }
            # Form (ii) names, then their whole-name peels (prefixes that start with '-'): the trie state after the dash alone.
            if ($dashLed.Count -gt 0) {
                $afterDash = Get-PrefixWalk $index $original $dash $tailStart $index.root $index.extra
                foreach ($at in $dashLed) {
                    $peeled = ('-' + $original.Substring($at)).ToLowerInvariant()
                    [void]$seen.Add($peeled)
                    if ($distinct.Add($peeled) -and $distinct.Count + 1 -gt $limit) { $script:prefixPeelOverflow = $true; return @($seen) }
                    if ($null -eq $afterDash.node -and $null -eq $afterDash.extra) { continue }
                    $ends = @(if ($afterDash.endsAtStop) { $at }) + @((Get-PrefixWalk $index $original $at $length $afterDash.node $afterDash.extra).ends)
                    foreach ($end in $ends) { if ($end -lt $length -and ($nextDash[$end] -eq $length -or $nextDash[$end] -eq $end)) { $wholeOffsets.Enqueue($end) } }
                }
            }
        }
        else { [void]$wholeReached.Add(0); foreach ($end in (Get-PrefixWalk $index $original 0 $length $index.root $index.extra).ends) { if ($nextDash[$end] -eq $length -or $nextDash[$end] -eq $end) { $wholeOffsets.Enqueue($end) } } }
        # Form (iii): suffixes that do not split, peeled from their start until nothing is added.
        while ($wholeOffsets.Count -gt 0) {
            $at = $wholeOffsets.Dequeue()
            if (-not $wholeReached.Add($at)) { continue }
            $peeled = $original.Substring($at).ToLowerInvariant()
            [void]$seen.Add($peeled)
            if ($distinct.Add($peeled) -and $distinct.Count + 1 -gt $limit) { $script:prefixPeelOverflow = $true; return @($seen) }
            foreach ($end in (Get-PrefixWalk $index $original $at $length $index.root $index.extra).ends) {
                if ($nextDash[$end] -eq $length -or $nextDash[$end] -eq $end) { $wholeOffsets.Enqueue($end) }
            }
        }
    }
    return @($seen)
}

function Get-PrefixWalk($Index, [string]$Text, [int]$From, [int]$Stop, $Node, $Extra, [switch]$AllowEmptyRest) {
    # r5 (pass 6 A3), r10: one walk of a prefix trie (and its overlay, New-OverlayPrefixIndex) along $Text from $From, starting at the trie
    # state ($Node, $Extra), consuming no character at or past $Stop and none that would leave nothing of $Text after it (a prefix is a
    # peel only when it ends strictly before the end of the name). @{ ends = positions (exclusive) past $From where a prefix ends; node;
    # extra = the state at $Stop when the walk got there, else $null; endsAtStop }. It stops at the first character no prefix continues
    # with, so it costs at most min(characters, longest prefix) steps.
    $ends = [System.Collections.Generic.List[int]]::new()
    $at = $From
    while ($at -lt $Stop -and ($null -ne $Node -or $null -ne $Extra)) {
        $key = Get-PrefixTrieKey $Text $at
        if (($at + $key.Length -ge $Text.Length -and -not ($AllowEmptyRest -and $at + $key.Length -eq $Text.Length)) -or $at + $key.Length -gt $Stop) { break }
        $script:scanCost.prefixSteps++
        $child = $null
        if ($null -ne $Node -and $Node.next.TryGetValue($key, [ref]$child)) { $Node = $child } else { $Node = $null }
        $extraChild = $null
        if ($null -ne $Extra -and $Extra.next.TryGetValue($key, [ref]$extraChild)) { $Extra = $extraChild } else { $Extra = $null }
        if ($null -eq $Node -and $null -eq $Extra) { break }
        $at += $key.Length
        if (($null -ne $Node -and $Node.end) -or ($null -ne $Extra -and $Extra.end)) { $ends.Add($at) }
    }
    $reachedStop = $at -eq $Stop -and ($null -ne $Node -or $null -ne $Extra)
    $endsAtStop = $reachedStop -and $ends.Count -gt 0 -and $ends[$ends.Count - 1] -eq $Stop
    if ($From -eq $Stop) { $reachedStop = $true; $endsAtStop = (($null -ne $Node -and $Node.end) -or ($null -ne $Extra -and $Extra.end)) }
    return @{ ends = $ends; node = $(if ($reachedStop) { $Node } else { $null }); extra = $(if ($reachedStop) { $Extra } else { $null }); endsAtStop = $endsAtStop }
}

function Get-FunctionAliasAttributes($Function) {
    # E5: the [Alias('n', ...)] attribute of a function's param block defines command aliases n -> the function. Each result is
    # @{ name; problem }: a name that is not a string constant is a problem (it could name any command).
    $results = [System.Collections.Generic.List[object]]::new()
    $paramBlock = $Function.Body.ParamBlock
    if ($null -eq $paramBlock) { return , $results }
    foreach ($attribute in @($paramBlock.Attributes)) {
        if ($attribute -isnot [System.Management.Automation.Language.AttributeAst]) { continue }
        # r1 pass 2 A5: every spelling the type resolves to ([Management.Automation.AliasAttribute] included), by reflection when it loads.
        $resolvedType = $null
        try { $resolvedType = $attribute.TypeName.GetReflectionAttributeType() } catch { $resolvedType = $null }
        $isAlias = ($null -ne $resolvedType -and $resolvedType.FullName -eq 'System.Management.Automation.AliasAttribute') -or
                   ((Get-TypeNameText $attribute.TypeName) -match '(?i)^((System\.)?Management\.Automation\.)?Alias(Attribute)?$')
        if (-not $isAlias) { continue }
        if (@($attribute.NamedArguments).Count -gt 0) { $results.Add(@{ name = ''; problem = 'an [Alias()] attribute with a named argument' }) }
        foreach ($argument in @($attribute.PositionalArguments)) {
            foreach ($operand in @(Expand-Operands $argument)) {
                $value = Get-ConstantString $operand
                if ($null -eq $value) { $results.Add(@{ name = ''; problem = "an [Alias()] attribute whose name is not a string constant ($(Get-AstSnippet $operand 160))" }) }
                else { $results.Add(@{ name = $value; problem = '' }) }
            }
        }
    }
    return , $results
}

function Test-StockOutNull($Command, $Root) {
    # r1 pass 2 A1: true when $Command runs the stock Out-Null: it resolves to out-null and nothing else, and neither the tree nor a -ModulePath
    # module defines a function named Out-Null.
    $names = @(Get-ResolvedCommandNames $Command)
    if ($names.Count -ne 1 -or $names[0] -ne 'out-null') { return $false }
    if ((Get-DefinedFunctionNameSet $Root).Contains('out-null')) { return $false }
    # r10 (sol r10 pass 11 A2): an alias a -ModulePath module's top-level code defines (`Set-Alias Out-Null Write-Output -Scope Global`)
    # replaces Out-Null in a template or body too, which reads its own aliases only; so does a module alias the scan cannot read.
    if (Test-ImportedAliasReplaces @('out-null')) { return $false }
    # r2 (r1 pass 3 A2): a function the function: drive defines (`${function:Out-Null} = {...}`, `Set-Item Function:Out-Null`), in the tree
    # or in a -ModulePath module, replaces it too; a write to that drive whose name the scan cannot read could be Out-Null.
    # r10 (sol r10 pass 11 A8): the modules' writes are one union read once per run (Get-ModuleProviderFunctionWrites), not a walk of
    # every module tree per Out-Null pipeline.
    foreach ($writes in @((Get-ProviderFunctionWrites $Root), (Get-ModuleProviderFunctionWrites))) {
        if ($writes.Contains('out-null') -or $writes.Contains('*')) { return $false }
    }
    return (-not (Get-ModuleFunctionNameSet).Contains('out-null'))
}

$script:moduleProviderWrites = $null
$script:moduleProviderWritesFor = $null

function Get-ModuleProviderFunctionWrites {
    # r10 (sol r10 pass 11 A8): Get-ProviderFunctionWrites of every -ModulePath module tree, as ONE set built once per module list.
    if ($null -eq $script:moduleProviderWrites -or -not [object]::ReferenceEquals($script:moduleProviderWritesFor, $script:prefixModuleAsts)) {
        $set = [System.Collections.Generic.HashSet[string]]::new([StringComparer]::OrdinalIgnoreCase)
        foreach ($tree in @($script:prefixModuleAsts)) { foreach ($name in (Get-ProviderFunctionWrites $tree)) { $script:scanCost.moduleNameWork++; [void]$set.Add([string]$name) } }
        $script:moduleProviderWrites = $set
        $script:moduleProviderWritesFor = $script:prefixModuleAsts
    }
    $script:scanCost.moduleNameWork++
    return , $script:moduleProviderWrites
}

function Test-ImportedAliasReplaces([string[]]$Names) {
    # r10 (sol r10 pass 11 A2): true when an alias a -ModulePath module's top-level code defines may answer to one of $Names (a bare,
    # lower-case command name): it names it, or it is an alias whose name the scan cannot read, or the modules' aliases are unreadable.
    $imported = $script:importedAliases
    if ($imported.problem -or @($imported.wildcard).Count -gt 0) { return $true }
    foreach ($name in $Names) { if (Test-AliasMapKey $imported.map ([string]$name)) { return $true } }
    return $false
}

$script:moduleFunctionNameSet = $null
$script:moduleFunctionNameSetFor = $null

function Get-ModuleFunctionNameSet {
    # r10 (sol r9 pass 10 A6): the bare names of every -ModulePath function, as a SET built once per run (rebuilt only if the list the scan
    # holds is replaced). Test-StockOutNull, Get-ItemPathOperands and Get-AliasContext each scanned the whole list per call: n Out-Null
    # pipelines or item reads next to n module functions cost n x n.
    $list = Get-Variable -Name moduleFunctions -Scope Script -ValueOnly -ErrorAction SilentlyContinue
    if ($null -eq $script:moduleFunctionNameSet -or -not [object]::ReferenceEquals($script:moduleFunctionNameSetFor, $list)) {
        $set = [System.Collections.Generic.HashSet[string]]::new([StringComparer]::OrdinalIgnoreCase)
        foreach ($name in @($list)) { $script:scanCost.moduleNameWork++; [void]$set.Add((Get-BareCommandName $name)) }
        $script:moduleFunctionNameSet = $set
        $script:moduleFunctionNameSetFor = $list
    }
    $script:scanCost.moduleNameWork++
    return , $script:moduleFunctionNameSet
}

function Get-ItemPathOperands($Command, [string[]]$ItemNames) {
    # r2 pass 5 A4 (pass 4 A9): the operands an item read binds to -Path / -LiteralPath, bound as the cmdlet binds them (Get-BoundOperands),
    # so a -Delimiter, -Filter or -Include value is not read as a path. Every operand (fail closed) when the names map to more than one
    # cmdlet or the binding cannot be read.
    $cmdletOf = @{ 'get-item' = 'Get-Item'; 'gi' = 'Get-Item'; 'get-childitem' = 'Get-ChildItem'; 'gci' = 'Get-ChildItem'; 'ls' = 'Get-ChildItem'; 'dir' = 'Get-ChildItem'
                   'get-content' = 'Get-Content'; 'gc' = 'Get-Content'; 'cat' = 'Get-Content'; 'type' = 'Get-Content'; 'get-itemproperty' = 'Get-ItemProperty'; 'gp' = 'Get-ItemProperty'
                   'get-itempropertyvalue' = 'Get-ItemPropertyValue'; 'gpv' = 'Get-ItemPropertyValue' }
    # r5 (pass 7 A3): a value piped in (`('fun' + 'ction:X') | Get-Item`) binds to -Path / -LiteralPath by pipeline, so the expression of the
    # element before this command is an operand on every return below. A command before it is a run-time-built value (the declared limit).
    $piped = @()
    if ($Command.Parent -is [System.Management.Automation.Language.PipelineAst]) {
        $position = Get-ChildPosition $Command.Parent.PipelineElements $Command
        if ($position -gt 0 -and $Command.Parent.PipelineElements[$position - 1] -is [System.Management.Automation.Language.CommandExpressionAst]) { $piped = @($Command.Parent.PipelineElements[$position - 1].Expression) }
    }
    $all = @(@(foreach ($element in @($Command.CommandElements | Select-Object -Skip 1)) { if ($element -is [System.Management.Automation.Language.CommandParameterAst]) { $element.Argument } else { $element } }) + $piped)
    $cmdlets = @($ItemNames | ForEach-Object { $cmdletOf[$_] } | Where-Object { $_ } | Select-Object -Unique)
    if ($cmdlets.Count -ne 1) { return $all }
    # r5 (pass 7 A4): only a STOCK item reader is narrowed to its path operands. A function the tree or a -ModulePath module defines
    # under an item name (`function Get-Content { ... Get-Item -LiteralPath $Delimiter }`), or a function: drive write that is or may be
    # one, runs instead of the cmdlet and may read any operand, so every operand is read.
    $top = Get-TreeTop $Command
    $defined = Get-DefinedFunctionNameSet $top
    $moduleNames = Get-ModuleFunctionNameSet
    foreach ($itemName in $ItemNames) {
        if ($defined.Contains($itemName) -or $moduleNames.Contains($itemName)) { return $all }
    }
    # r10 (sol r10 pass 11 A2 sibling): a module alias under an item name runs its target instead of the cmdlet.
    if (Test-ImportedAliasReplaces $ItemNames) { return $all }
    # r10 (sol r10 pass 11 A8 sibling): the tree's writes and the modules' union, not a walk of every module tree per item read.
    foreach ($writes in @((Get-ProviderFunctionWrites $top), (Get-ModuleProviderFunctionWrites))) {
        if ($writes.Contains('*') -or @($ItemNames | Where-Object { $writes.Contains($_) }).Count -gt 0) { return $all }
    }
    # r5 (pass 6 A5): a resolved name that is not an item name is allowed when it is only an alias the tree defines (`Set-Alias Read-Fixture
    # Get-Content`): it runs its target, which Resolve-CommandNames already followed into $ItemNames. Such a name is no function of the
    # tree or of a -ModulePath module and no session command of its own (an alias defined after the call, or in a branch, would leave
    # that command running); with any of those, or a wildcard alias or an alias problem, every operand is read (fail closed).
    $context = Get-AliasContext $Command
    $others = @(Get-ResolvedCommandNames $Command | Where-Object { $ItemNames -notcontains $_ })
    if ($others.Count -gt 0) {
        if ($context.problem -or @($context.wildcard).Count -gt 0) { return $all }
        foreach ($other in $others) {
            if (-not (Test-AliasMapKey $context.map $other) -or $defined.Contains($other) -or $moduleNames.Contains($other)) { return $all }
            $session = Get-SessionCommand $other
            if ($null -ne $session -and [string]$session.CommandType -ne 'Alias') { return $all }
        }
    }
    $bound = Get-BoundOperands $Command $cmdlets[0]
    if ($bound.problem) { return $all }
    return @(@(foreach ($key in @('Path', 'LiteralPath')) { if ($bound.named.ContainsKey($key)) { $bound.named[$key] } }) + $piped)
}

function Get-DefinedFunctionNameSet($Root) {
    # r2 pass 5 A3: the bare names of every function a tree defines, as a SET cached per tree (one walk; a lookup per S2 read, not a scan).
    if (-not $script:definedFunctionNames.ContainsKey($Root)) {
        $set = [System.Collections.Generic.HashSet[string]]::new([StringComparer]::OrdinalIgnoreCase)
        foreach ($definition in @($Root.FindAll({ param($x) $x -is [System.Management.Automation.Language.FunctionDefinitionAst] }, $true))) { [void]$set.Add((Get-BareCommandName $definition.Name)) }
        $script:definedFunctionNames[$Root] = $set
    }
    return , $script:definedFunctionNames[$Root]
}

function Get-ProviderFunctionWrites($Root) {
    # r2 (r1 pass 3 A2, A5): the bare names of the functions a tree defines through the function: drive, cached per tree: an assignment to
    # ${function:X}, or an item-writing command (Set-Item, New-Item, Copy-Item, ...) whose operand is a function:, alias: or variable: path
    # (Test-EngineDriveOperand). '*' when such a path has no value the scan can read.
    # r2 pass 4 A1: the set is returned with the unary comma, so an EMPTY set is not unrolled to $null by the pipeline.
    if ($script:providerFunctionWrites.ContainsKey($Root)) { return , $script:providerFunctionWrites[$Root] }
    $writes = [System.Collections.Generic.HashSet[string]]::new([StringComparer]::OrdinalIgnoreCase)
    $script:providerFunctionWrites[$Root] = $writes
    foreach ($n in @($Root.FindAll({ param($x) $x -is [System.Management.Automation.Language.VariableExpressionAst] -or $x -is [System.Management.Automation.Language.CommandAst] }, $true))) {
        if ($n -is [System.Management.Automation.Language.VariableExpressionAst]) {
            if ($n.VariablePath.UserPath -match '^(?i:function):(.*)$' -and (Test-AssignmentTargetNode $n)) { [void]$writes.Add((Get-BareCommandName (Get-ProviderLeaf $Matches[1]))) }
            continue
        }
        # r11 (sol r10 pass 12 A1): removing or clearing a function: item changes what its name runs too (the session command of that name
        # answers again), so a removal is a write of that name here.
        if (@(Get-ResolvedCommandNames $n | Where-Object { $script:engineItemWriteCommands -contains $_ -or $script:engineItemRemoveCommands -contains $_ }).Count -eq 0) { continue }
        foreach ($element in @($n.CommandElements | Select-Object -Skip 1)) {
            $operand = if ($element -is [System.Management.Automation.Language.CommandParameterAst]) { $element.Argument } else { $element }
            if ($null -eq $operand -or -not (Test-EngineDriveOperand $operand $Root)) { continue }
            $reduced = Get-VerifiedReduction $operand $Root
            if ($null -ne $reduced -and $reduced.value -match '^\s*(?:[A-Za-z0-9_.]+\\)?(?i:function)::?(.*)$') { [void]$writes.Add((Get-BareCommandName (Get-ProviderLeaf $Matches[1]))) }
            elseif ($null -eq $reduced -or $reduced.value -notmatch '^\s*(?:[A-Za-z0-9_.]+\\)?(?i:alias|variable)::?') { [void]$writes.Add('*') }
        }
    }
    return , $writes
}

function Test-FragmentsCanSpell($Operand, [string[]]$Words) {
    # r1 pass 2 A3: an operand built only from literals whose fragments, in ANY order (a -f format reorders them), hold the letters of one of
    # $Words. Numbers inside a [char] cast count as their character. Case-insensitive letter multiset containment.
    if (-not (Test-BuiltFromLiteralsOnly $Operand)) { return $false }
    $letters = [System.Text.StringBuilder]::new()
    foreach ($s in @($Operand.FindAll({ param($x) $x -is [System.Management.Automation.Language.StringConstantExpressionAst] -or $x -is [System.Management.Automation.Language.ExpandableStringExpressionAst] }, $true))) { [void]$letters.Append([string]$s.Value) }
    # r11 (sol r10 pass 12 A3): a [char] cast of ANY numeric literal (102L, 102u, 102s, 102ul, not only an Int32) is its character
    # (Get-ConstantTyped reads it), a string inside one is already counted above, and any other value in a [char] or [char[]] cast is a
    # character the scan cannot read: it may be any letter, so the operand can spell the word (fails closed).
    foreach ($c in @($Operand.FindAll({ param($x) $x -is [System.Management.Automation.Language.ConvertExpressionAst] -and (Get-TypeNameText $x.Type.TypeName) -match '(?i)^(System\.)?char(\[\])?$' }, $true))) {
        # r19 pass 1 A5: an assembly-qualified char type may be another assembly's type of that name: its value is a character the scan
        # cannot read, so the operand may spell the word (fails closed).
        if (Test-TypeNameQualified $c.Type.TypeName) { return $true }
        $typed = Get-ConstantTyped $c
        if ($null -ne $typed) { [void]$letters.Append($typed.value); continue }
        $child = Get-GroupedOperand $c.Child
        if ($child -is [System.Management.Automation.Language.StringConstantExpressionAst]) { continue }
        if ((Get-TypeNameText $c.Type.TypeName) -notmatch '\[\]$') { return $true }
        foreach ($k in @($c.Child.FindAll({ param($x) $x -isnot [System.Management.Automation.Language.ArrayLiteralAst] -and $x -isnot [System.Management.Automation.Language.ParenExpressionAst] -and
                                                   $x -isnot [System.Management.Automation.Language.PipelineAst] -and $x -isnot [System.Management.Automation.Language.CommandExpressionAst] -and
                                                   $x -isnot [System.Management.Automation.Language.ArrayExpressionAst] -and $x -isnot [System.Management.Automation.Language.StatementBlockAst] }, $true))) {
            if ($k -is [System.Management.Automation.Language.StringConstantExpressionAst]) { continue }
            if ($k -isnot [System.Management.Automation.Language.ConstantExpressionAst]) { return $true }
            try { [void]$letters.Append([char]$k.Value) } catch { return $true }
        }
    }
    $have = @{}
    foreach ($ch in $letters.ToString().ToLowerInvariant().ToCharArray()) { $have[$ch] = 1 + [int]$have[$ch] }
    foreach ($word in $Words) {
        $need = @{}
        foreach ($ch in $word.ToLowerInvariant().ToCharArray()) { $need[$ch] = 1 + [int]$need[$ch] }
        if (@($need.PSBase.Keys | Where-Object { [int]$have[$_] -lt $need[$_] }).Count -eq 0) { return $true }
    }
    return $false
}

function Get-VariableReads($Root, [string]$Name) {
    # Every VariableExpressionAst under $Root naming $Name (scope qualifier ignored), from a per-tree index built by one walk.
    if (-not $script:variableReadIndexes.ContainsKey($Root)) {
        $index = [System.Collections.Generic.Dictionary[string, object]]::new([StringComparer]::OrdinalIgnoreCase)
        foreach ($n in @($Root.FindAll({ param($x) $x -is [System.Management.Automation.Language.VariableExpressionAst] }, $true))) {
            $key = (Get-VariableName $n).name
            if (-not $index.ContainsKey($key)) { $index[$key] = [System.Collections.Generic.List[object]]::new() }
            $index[$key].Add($n)
        }
        $script:variableReadIndexes[$Root] = $index
    }
    $found = $null
    if ($script:variableReadIndexes[$Root].TryGetValue($Name, [ref]$found)) { return @($found) }
    return @()
}

function Get-OtherBindingIndex($Root) {
    # Get-OtherBindings -SkipVariableParameters for every name at once, from ONE walk of the tree (r1 adversary A5: a per-variable walk made
    # n reductions or n S3 origins cost n full walks). name -> tags ('unbound' for a parameter; 'other' for a foreach variable, a data
    # section, a multi-target assignment, [ref]).
    if ($script:otherBindingIndexes.ContainsKey($Root)) { return $script:otherBindingIndexes[$Root] }
    $index = [System.Collections.Generic.Dictionary[string, object]]::new([StringComparer]::OrdinalIgnoreCase)
    $add = { param([string]$Name, [string]$Tag) if (-not $index.ContainsKey($Name)) { $index[$Name] = [System.Collections.Generic.List[string]]::new() }; $index[$Name].Add($Tag) }
    foreach ($node in @($Root.FindAll({ param($n) $n -is [System.Management.Automation.Language.ParameterAst] -or $n -is [System.Management.Automation.Language.ForEachStatementAst] -or
                                                 $n -is [System.Management.Automation.Language.DataStatementAst] -or $n -is [System.Management.Automation.Language.AssignmentStatementAst] -or
                                                 $n -is [System.Management.Automation.Language.ConvertExpressionAst] }, $true))) {
        if ($node -is [System.Management.Automation.Language.ParameterAst]) { & $add (Get-VariableName $node.Name).name 'unbound' }
        elseif ($node -is [System.Management.Automation.Language.ForEachStatementAst]) { & $add (Get-VariableName $node.Variable).name 'other' }
        elseif ($node -is [System.Management.Automation.Language.DataStatementAst]) { if (-not [string]::IsNullOrEmpty($node.Variable)) { & $add ([string]$node.Variable) 'other' } }
        elseif ($node -is [System.Management.Automation.Language.AssignmentStatementAst]) {
            $left = Get-AssignmentTarget $node.Left
            if ($left -is [System.Management.Automation.Language.ArrayLiteralAst] -or $left -is [System.Management.Automation.Language.ParenExpressionAst]) {
                foreach ($v in @($left.FindAll({ param($n) $n -is [System.Management.Automation.Language.VariableExpressionAst] }, $true))) { & $add (Get-VariableName $v).name 'other' }
            }
        }
        elseif ((Get-TypeNameText $node.Type.TypeName) -ieq 'ref' -and $node.Child -is [System.Management.Automation.Language.VariableExpressionAst]) { & $add (Get-VariableName $node.Child).name 'other' }
    }
    $script:otherBindingIndexes[$Root] = $index
    return $index
}

function Test-PatternMayReachName([string]$Pattern, [string]$Name) {
    # r14 (sol r14 pass 1 A2): true when the census would make $Name read $Pattern (Get-RoutePatternFiling): it cannot be filed (general),
    # or it is filed under a head $Name starts with, a tail $Name ends with, or an infix run $Name contains (a superset of the one key the
    # census picks). An exact name is false: the census files it under that name and the per-name cap never counts it.
    $filing = Get-RoutePatternFiling $Pattern
    if ($null -eq $filing) { return $true }
    if ($filing.ContainsKey('exact') -or $filing.ContainsKey('wide')) { return $false }
    if ($filing.ContainsKey('infix')) { return (@($filing.infix | Where-Object { $Name.IndexOf($_, [StringComparison]::OrdinalIgnoreCase) -ge 0 }).Count -gt 0) }
    return (($null -ne $filing.prefix -and $Name.StartsWith($filing.prefix, [StringComparison]::OrdinalIgnoreCase)) -or
            ($null -ne $filing.suffix -and $Name.EndsWith($filing.suffix, [StringComparison]::OrdinalIgnoreCase)))
}

function Get-RoutePatternFiling([string]$Tail) {
    # How the census files one variable name pattern (a variable: tail, or a variable command's -Name / -Include value): @{ exact } (a
    # plain name), @{ prefix; suffix } (a literal head and/or tail), @{ infix } (its literal runs), or $null (general: every name reads it).
    # Filing only narrows the candidates a name reads; the route itself still compares the real pattern.
    # r13 (sol r12 pass 3 A1): every key is printable ASCII, matched CASE-SENSITIVELY (-cmatch): a case-insensitive [A-Za-z] admits
    # U+212A KELVIN SIGN, which PowerShell's -like folds to k while the ordinal-ignore-case buckets never equal it to 'k'.
    if ($Tail -cnotmatch '^[!-~]+$') { return $null }
    # r12 (sol r12 pass 1 A3): a character class ('z[0-9]') matches exactly ONE character, as '?' does, so for filing a tail whose classes
    # are all well formed (one or more characters, no bracket inside) reads as the same tail with each class turned into '?'.
    # r12 pass 2 A1: and only a class PowerShell's own matcher accepts ('z[z-a]', a reversed range, it rejects; the route proof then reads
    # the pattern as one that may match any name, so it stays general).
    $shape = $Tail
    $classValid = $false
    if ($Tail -match '[\[\]]') { try { [void][System.Management.Automation.WildcardPattern]::new($Tail, [System.Management.Automation.WildcardOptions]::IgnoreCase).IsMatch(''); $classValid = $true } catch { $classValid = $false } }
    if ($classValid -and $Tail -match '^(?:[^\[\]]|\[[^\[\]]+\])*$' -and $Tail -notmatch '[`$(\\/]') { $shape = $Tail -replace '\[[^\[\]]+\]', '?' }
    # r5 (pass 7 A9): a tail with no wildcard ('*', '?', '[', ']', '`') and none of the characters Test-VariableTailReaches reads as
    # computed ('$', '(', '\', '/') is a plain -like equality ('unrelated-00' included).
    if ($Tail -notmatch '[*?\[\]`$(\\/]') { return @{ exact = $Tail } }
    if ($shape -match '[\[\]`$(\\/]') { return $null }
    # r8 (sol r7 P9-A5): only '*' and '?' after a literal head: filed under the head (byPrefix). r12 pass 14 A3: its literal tail, when it
    # ends with one, is the other key it may be filed under (the one the fewer patterns share).
    if ($shape -match '^([^*?]+)[*?]') {
        $head = $Matches[1]
        $tailRun = if ($shape -match '[*?]([^*?]+)$') { $Matches[1] } else { $null }
        return @{ prefix = $head; suffix = $tailRun }
    }
    # r10 (sol r9 pass 10 A3): a leading wildcard and a literal tail run: filed under the run (bySuffix).
    if ($shape -match '[*?]([^*?]+)$') { return @{ prefix = $null; suffix = $Matches[1] } }
    # r11 (sol r10 pass 11 A7, pass 12 A4; pass 13 A5): wildcards at both ends: filed under one of its literal runs (byInfix), the one the
    # fewest patterns share. A pattern with no literal character at all ('*', '*?*') stays general.
    if ($shape -match '[^*?]') { return @{ infix = @($shape -split '[*?]' | Where-Object { $_ } | Sort-Object -Unique) } }
    return $null
}

function Test-RouteCensus($Root) {
    # r1 pass 2 A7: ONE walk per tree answering "could any node here be a Get-VariableRouteBinding route for SOME name?" (a conservative
    # superset of its return points, -SkipEscape). When none could, every name's route is '' without a per-name walk.
    $census = Get-RouteCandidates $Root
    return ($census.global -or $census.nodes.Count -gt 0)
}

function Get-RouteCandidates($Root) {
    # r2 (r1 pass 3 A10): the census keeps the route CANDIDATES (every node that could be a Get-VariableRouteBinding return point for some
    # name, a superset of them, -SkipEscape) instead of stopping at the first, so a name's route is decided by those nodes alone: one
    # unrelated Set-Variable no longer makes each of n carrier names walk the whole tree. global = an alias or -Prefix the scan cannot read
    # (every name, the full walk). An item command is a candidate only with an operand that names, or whose literal fragments can spell,
    # the variable: drive -- the only item-command shapes the route reads.
    # r3 (r2 pass 5 A2, = pass 4 A5): a variable command that can bind ONLY the constant, wildcard-free names it lists (no variable
    # parameter, no variable: operand, not an item or rename command) is filed under those names (byName); every other candidate is
    # general. A name's route reads the general candidates and its own bucket, in tree order (Get-EngineVariableRoute), so n unrelated
    # `Set-Variable -Name other<i>` next to n carriers no longer cost every carrier all n of them.
    if ($script:routeCensus.ContainsKey($Root)) { return $script:routeCensus[$Root] }
    $census = @{ global = $false; nodes = [System.Collections.Generic.List[object]]::new(); general = [System.Collections.Generic.List[object]]::new()
                 byName = [System.Collections.Generic.Dictionary[string, object]]::new([StringComparer]::OrdinalIgnoreCase)
                 byPrefix = [System.Collections.Generic.Dictionary[string, object]]::new([StringComparer]::OrdinalIgnoreCase); maxPrefix = 0
                 bySuffix = [System.Collections.Generic.Dictionary[string, object]]::new([StringComparer]::OrdinalIgnoreCase)
                 headTrie = (New-RouteTrieNode); tailTrie = (New-RouteTrieNode)
                 byInfix = [System.Collections.Generic.Dictionary[string, object]]::new([StringComparer]::OrdinalIgnoreCase); infixTrie = (New-RouteTrieNode)
                 order = [System.Collections.Generic.Dictionary[object, int]]::new([System.Collections.Generic.ReferenceEqualityComparer]::Instance)
                 # r13 pass 1 A4: the PATTERNS filed in each head, tail or infix bucket (one command may file several in one bucket), which
                 # the per-name cap counts; and wide, set when one variable command lists more names than the cap.
                 patternCounts = [System.Collections.Generic.Dictionary[object, int]]::new([System.Collections.Generic.ReferenceEqualityComparer]::Instance)
                 # r14 (sol r13 pass 3 A1): the name patterns of the general candidates (every name reads them all) and of every candidate
                 # (a name outside the bucket alphabet reads them all), which the per-name cap bounds as it bounds a bucket.
                 generalPatterns = 0; patternTotal = 0
                 wide = '' }
    $script:routeCensus[$Root] = $census
    if ((Get-AliasContext $Root).problem -or (Get-CommandPrefixes $Root).problem) { $census.global = $true; return $census }
    $renameCommands = @('rename-item', 'rni', 'ren', 'move-item', 'mi', 'move', 'mv', 'copy-item', 'cpi', 'copy', 'cp')
    $infixPending = [System.Collections.Generic.List[object]]::new()
    $infixShare = [System.Collections.Generic.Dictionary[string, int]]::new([StringComparer]::OrdinalIgnoreCase)
    # r12 (sol r11 pass 14 A3): head and tail patterns are filed after the walk too, like the infix ones: a pattern with both a literal
    # head and a literal tail ('variable:q*Z') matches only names that start with the head AND end with the tail, so it is filed under the
    # one the fewer patterns share. n copies of 'q*Z' next to n names q<i> no longer cost every name the whole q bucket.
    $affixPending = [System.Collections.Generic.List[object]]::new()
    $headShare = [System.Collections.Generic.Dictionary[string, int]]::new([StringComparer]::OrdinalIgnoreCase)
    $tailShare = [System.Collections.Generic.Dictionary[string, int]]::new([StringComparer]::OrdinalIgnoreCase)
    foreach ($n in @($Root.FindAll({ param($x) $true }, $true))) {
        $candidate = $false
        # r13 (sol r12 pass 3 A2): the filings of a candidate (Get-RoutePatternFiling, one per name pattern it can bind), or $null: general.
        $filings = $null
        # r14 (sol r13 pass 3 A1): how many name patterns the route proof compares at this node for each name it reads: a variable command
        # compares each name operand (at most one per value it lists), a variable: string or $variable: path one tail, any other route
        # command one parameter or path; a name-blind node (the session-state API, a type, a member) compares none (it answers every name).
        $weight = 0
        if ($n -is [System.Management.Automation.Language.CommandAst]) {
            $names = @(Get-ResolvedCommandNames $n)
            if (@($names | Where-Object { $script:variableCommands -contains $_ -or $renameCommands -contains $_ }).Count -gt 0) {
                $candidate = $true; $filings = Get-ConstantVariableCommandNames $n $names
                # The name operands Get-VariableRouteBinding compares one by one (the same arguments it reads), at least one.
                $weight = 0
                foreach ($argument in (Get-AliasNameArguments $n 'Set-Variable')) { if ($null -ne $argument) { $weight += @(Expand-Operands $argument).Count } }
                foreach ($argument in (Get-NamedArguments $n @('Include') 'Get-Variable')) { if ($null -ne $argument) { $weight += @(Expand-Operands $argument).Count } }
                if ($weight -lt 1) { $weight = 1 }
            }
            if (-not $candidate) {
                $own = @(foreach ($resolved in $names) { Get-VariableParameterSpellings $resolved })
                if (@($n.CommandElements | Where-Object { $_ -is [System.Management.Automation.Language.CommandParameterAst] -and (Test-VariableParameterElement $n $_ $own) }).Count -gt 0) { $candidate = $true }
            }
            if (-not $candidate) {
                $isItem = @($names | Where-Object { $script:itemCommands -contains $_ }).Count -gt 0
                foreach ($element in @($n.CommandElements | Select-Object -Skip 1)) {
                    $operandRoot = if ($element -is [System.Management.Automation.Language.CommandParameterAst]) { $element.Argument } else { $element }
                    if ($null -eq $operandRoot) { continue }
                    foreach ($operand in @(Expand-Operands $operandRoot)) {
                        $constant = Get-ConstantString $operand
                        if ($null -ne $constant -and $constant -match $script:variableRoute) { $candidate = $true; break }
                        # r15 (sol r14 pass 3 A5 sibling): the same answer as joining every string constant under the operand and matching
                        # 'variable', read from the tree's bottom-up fragment index (Test-FragmentsSpellVariable), so nested item commands do not
                        # each re-walk the operands inside them.
                        if ($isItem -and $null -eq $constant -and (Test-FragmentsSpellVariable $operand)) { $candidate = $true; break }
                    }
                    if ($candidate) { break }
                }
            }
            # r14 (sol r14 pass 1 A1): every step a name's proof takes at this command counts: its variable-binding parameters and its
            # operands that are not plain strings (Get-RouteCommandShape), and each operand of a rename, move or copy (compared by name).
            if ($candidate) {
                $commandShape = Get-RouteCommandShape $n
                $weight += $commandShape.binders.Count + $commandShape.checked.Count
                if (@($names | Where-Object { $renameCommands -contains $_ }).Count -gt 0) {
                    foreach ($element in @($n.CommandElements | Select-Object -Skip 1)) {
                        $operandRoot = if ($element -is [System.Management.Automation.Language.CommandParameterAst]) { $element.Argument } else { $element }
                        if ($null -ne $operandRoot) { $weight += @(Expand-Operands $operandRoot).Count }
                    }
                }
            }
            if ($candidate -and $weight -lt 1) { $weight = 1 }
        }
        elseif ($n -is [System.Management.Automation.Language.StringConstantExpressionAst] -or $n -is [System.Management.Automation.Language.ExpandableStringExpressionAst]) {
            if (([string]$n.Value) -match $script:variableRoute -or $script:sessionMemberNames -icontains ([string]$n.Value).Trim()) { $candidate = $true }
            if (([string]$n.Value) -match $script:variableRoute) { $weight = 1 }
            # r5 (pass 6 A2): a string node is a route for a name only through Test-VariableTailReaches on its own tail (or, name-blind, as a
            # session member name). A tail of letters, digits and '_' alone has no wildcard, separator or computed part, so it reaches
            # exactly the name it spells: the node is filed under that name, and n quoted 'variable:unrelated<i>' strings no longer sit in
            # the general list every carrier's proof reads.
            if ($candidate -and $script:sessionMemberNames -inotcontains ([string]$n.Value).Trim() -and ([string]$n.Value) -match $script:variableRoute) {
                # r13 (sol r12 pass 3 A2): the filing rules live in Get-RoutePatternFiling, shared with the variable commands' names.
                $filing = Get-RoutePatternFiling (Get-ProviderLeaf $Matches[1])
                $filings = if ($null -ne $filing) { @($filing) } else { $null }
            }
        }
        elseif ($n -is [System.Management.Automation.Language.BinaryExpressionAst]) {
            $folded = Get-ConstantString $n
            if ($null -ne $folded -and $script:sessionMemberNames -icontains $folded.Trim()) { $candidate = $true }
        }
        elseif ($n -is [System.Management.Automation.Language.VariableExpressionAst]) {
            if ($n.VariablePath.UserPath -match '^(?i:variable):' -or (Get-ProviderLeaf $n.VariablePath.UserPath) -ieq 'ExecutionContext') { $candidate = $true }
            if ($n.VariablePath.UserPath -match '^(?i:variable):') { $weight = 1 }
        }
        elseif ($n -is [System.Management.Automation.Language.MemberExpressionAst]) {
            $memberName = Get-MemberNameValue $n.Member
            # r14 (sol r14 pass 1 A1): a member name the scan cannot read is a route only on a receiver that may be the session
            # (Get-VariableRouteBinding answers it the same way for every name); `$map.$key` on a hashtable is no candidate, so n of them
            # no longer sit in the general list every name re-reads.
            if ($null -eq $memberName) { if (Test-MemberReceiverMayBeSession $n $Root) { $candidate = $true } }
            elseif ($script:sessionMemberNames -icontains $memberName) { $candidate = $true }
        }
        elseif ($n -is [System.Management.Automation.Language.TypeExpressionAst] -or $n -is [System.Management.Automation.Language.TypeConstraintAst]) {
            if ((Get-TypeNameText $n.TypeName) -match '(?i)(^|\.)(psvariable|SessionState|SessionStateProxy|PSVariableIntrinsics)$') { $candidate = $true }
        }
        if (-not $candidate) { continue }
        $census.order[$n] = $census.nodes.Count
        $census.nodes.Add($n)
        $census.patternTotal += $(if ($null -ne $filings) { [Math]::Max($weight, $filings.Count) } else { $weight })
        if ($null -eq $filings) { $census.general.Add($n); $census.generalPatterns += $weight; continue }
        # r13 (sol r12 pass 3 A2): a node with several name patterns (Get-Variable -Name 'z*', 'q0*') is filed under each; a name that reads
        # two of its buckets meets it twice, and the merge (Get-RouteBucketNodes) keeps it once.
        foreach ($filing in $filings) {
            $script:scanCost.routeChars++
            # r13 pass 1 A4: a command listing more names than the per-name cap may reach any name (each name's proof would read all of them).
            if ($filing.ContainsKey('wide')) { if (-not $census.wide) { $census.wide = [string]$filing.wide }; continue }
            if ($filing.ContainsKey('exact')) {
                $key = [string]$filing.exact
                if (-not $census.byName.ContainsKey($key)) { $census.byName[$key] = [System.Collections.Generic.List[object]]::new() }
                $bucket = $census.byName[$key]
                if ($bucket.Count -eq 0 -or -not [object]::ReferenceEquals($bucket[$bucket.Count - 1], $n)) { $bucket.Add($n) }
            }
            elseif ($filing.ContainsKey('infix')) {
                $infixPending.Add(@($n, $filing.infix))
                foreach ($segment in $filing.infix) { $script:scanCost.routeChars++; $infixShare[$segment] = 1 + $(if ($infixShare.ContainsKey($segment)) { $infixShare[$segment] } else { 0 }) }
            }
            else {
                $prefixKey = $filing.prefix; $suffixKey = $filing.suffix
                $affixPending.Add(@($n, $prefixKey, $suffixKey))
                if ($null -ne $prefixKey) { $headShare[$prefixKey] = 1 + $(if ($headShare.ContainsKey($prefixKey)) { $headShare[$prefixKey] } else { 0 }) }
                if ($null -ne $suffixKey) { $tailShare[$suffixKey] = 1 + $(if ($tailShare.ContainsKey($suffixKey)) { $tailShare[$suffixKey] } else { 0 }) }
            }
        }
    }
    # r12 pass 14 A3: each head or tail pattern is filed, in tree order, under its head (byPrefix) or its tail (bySuffix); one with both goes
    # under the key the fewer patterns share (ties: the longer key, then the tail).
    foreach ($pending in $affixPending) {
        $script:scanCost.routeChars++
        $node = $pending[0]; $head = $pending[1]; $tailRun = $pending[2]
        $useTail = $null -eq $head -or ($null -ne $tailRun -and ($tailShare[$tailRun] -lt $headShare[$head] -or
                   ($tailShare[$tailRun] -eq $headShare[$head] -and $tailRun.Length -ge $head.Length)))
        if ($useTail) {
            if (-not $census.bySuffix.ContainsKey($tailRun)) {
                $census.bySuffix[$tailRun] = [System.Collections.Generic.List[object]]::new()
                Add-RouteTrieBucket $census.tailTrie $tailRun $census.bySuffix[$tailRun] $true
            }
            $tailBucket = $census.bySuffix[$tailRun]
            if ($tailBucket.Count -eq 0 -or -not [object]::ReferenceEquals($tailBucket[$tailBucket.Count - 1], $node)) { $tailBucket.Add($node) }
            $census.patternCounts[$tailBucket] = 1 + $(if ($census.patternCounts.ContainsKey($tailBucket)) { $census.patternCounts[$tailBucket] } else { 0 })
            continue
        }
        if (-not $census.byPrefix.ContainsKey($head)) {
            $census.byPrefix[$head] = [System.Collections.Generic.List[object]]::new()
            Add-RouteTrieBucket $census.headTrie $head $census.byPrefix[$head] $false
        }
        $headBucket = $census.byPrefix[$head]
        if ($headBucket.Count -eq 0 -or -not [object]::ReferenceEquals($headBucket[$headBucket.Count - 1], $node)) { $headBucket.Add($node) }
        $census.patternCounts[$headBucket] = 1 + $(if ($census.patternCounts.ContainsKey($headBucket)) { $census.patternCounts[$headBucket] } else { 0 })
        if ($head.Length -gt $census.maxPrefix) { $census.maxPrefix = $head.Length }
    }
    # r11 pass 13 A5: each infix pattern is filed, in tree order, under the literal run the fewest patterns share (ties: the longest run).
    foreach ($pending in $infixPending) {
        $best = $null
        foreach ($segment in $pending[1]) {
            $script:scanCost.routeChars++
            if ($null -eq $best -or $infixShare[$segment] -lt $infixShare[$best] -or ($infixShare[$segment] -eq $infixShare[$best] -and $segment.Length -gt $best.Length)) { $best = $segment }
        }
        if (-not $census.byInfix.ContainsKey($best)) {
            $census.byInfix[$best] = [System.Collections.Generic.List[object]]::new()
            Add-RouteTrieBucket $census.infixTrie $best $census.byInfix[$best] $false
        }
        $infixBucket = $census.byInfix[$best]
        if ($infixBucket.Count -eq 0 -or -not [object]::ReferenceEquals($infixBucket[$infixBucket.Count - 1], $pending[0])) { $infixBucket.Add($pending[0]) }
        $census.patternCounts[$infixBucket] = 1 + $(if ($census.patternCounts.ContainsKey($infixBucket)) { $census.patternCounts[$infixBucket] } else { 0 })
    }
    # r14 (sol r13 pass 3 A1): the general candidates are read by EVERY name, so their name patterns count toward the per-name cap as a
    # bucket's do: past $script:routeInfixLimit (n `Get-Variable -Name '[z]'`, a class pattern with no literal key, or n '<U+03A9>*') every
    # name's route is unreadable (fail closed), read once, instead of each of n names comparing all n patterns.
    if ($census.generalPatterns -gt $script:routeInfixLimit -and -not $census.wide) {
        $census.wide = "more than $($script:routeInfixLimit) variable name patterns the census cannot file (each name would read all of them)"
    }
    Complete-RouteInfixAutomaton $census.infixTrie
    return $census
}

function Complete-RouteInfixAutomaton($Trie) {
    # r11 (sol r10 pass 11 A7, pass 12 A4): the Aho-Corasick links of the infix trie, by one breadth-first walk: each node's fail link is
    # the longest proper suffix of its key that is also a key prefix, and its out link the nearest node on that fail chain that files a
    # bucket. Get-RouteBucketNodes then finds every infix key a name contains in one pass over the name.
    $Trie.fail = $Trie
    $Trie.out = $null
    $queue = [System.Collections.Generic.Queue[object]]::new()
    foreach ($entry in $Trie.next.GetEnumerator()) { $entry.Value.fail = $Trie; $entry.Value.out = $null; $queue.Enqueue($entry.Value) }
    while ($queue.Count -gt 0) {
        $node = $queue.Dequeue()
        foreach ($entry in $node.next.GetEnumerator()) {
            $child = $entry.Value
            $fail = $node.fail
            $target = $null
            while ($true) {
                $script:scanCost.routeNodes++
                $next = $null
                if ($fail.next.TryGetValue($entry.Key, [ref]$next) -and -not [object]::ReferenceEquals($next, $child)) { $target = $next; break }
                if ([object]::ReferenceEquals($fail, $Trie)) { $target = $Trie; break }
                $fail = $fail.fail
            }
            $child.fail = $target
            $child.out = if ($null -ne $target.bucket) { $target } else { $target.out }
            $queue.Enqueue($child)
        }
    }
}

function Get-ConstantVariableCommandNames($Command, $Names) {
    # r3 (r2 pass 5 A2): the names a variable command can bind when that is ALL it can bind in Get-VariableRouteBinding -- it resolves to
    # no item or rename command, no parameter of it binds a variable, no operand reads as a variable: path, and every name operand
    # (Get-AliasNameArguments, Get-Variable -Include) is a constant made of letters, digits and '_' (so -like is plain equality) -- else $null.
    if (@($Names | Where-Object { $script:itemCommands -contains $_ -or @('rename-item', 'rni', 'ren', 'move-item', 'mi', 'move', 'mv', 'copy-item', 'cpi', 'copy', 'cp') -contains $_ }).Count -gt 0) { return $null }
    $own = @(foreach ($resolved in $Names) { Get-VariableParameterSpellings $resolved })
    foreach ($element in @($Command.CommandElements | Select-Object -Skip 1)) {
        if ($element -is [System.Management.Automation.Language.CommandParameterAst] -and (Test-VariableParameterElement $Command $element $own)) { return $null }
        $operandRoot = if ($element -is [System.Management.Automation.Language.CommandParameterAst]) { $element.Argument } else { $element }
        if ($null -eq $operandRoot) { continue }
        foreach ($operand in @(Expand-Operands $operandRoot)) {
            $constant = Get-ConstantString $operand
            if ($null -ne $constant -and $constant -match $script:variableRoute) { return $null }
        }
    }
    $arguments = [System.Collections.Generic.List[object]]::new()
    foreach ($argument in (Get-AliasNameArguments $Command 'Set-Variable')) { $arguments.Add($argument) }
    foreach ($argument in (Get-NamedArguments $Command @('Include') 'Get-Variable')) { if ($null -ne $argument) { $arguments.Add($argument) } }
    if ($arguments.Count -eq 0) { return $null }
    # r13 (sol r12 pass 3 A1, A2; pass 2 A2): each name is filed by Get-RoutePatternFiling, as a variable: tail is: a plain ASCII name
    # under itself, matched case-sensitively (a Kelvin sign is not 'K', so 'K0001' with U+212A stays general and reaches $k0001 as -like
    # does); a wildcard name under its literal head, tail or infix run, where the per-name cap of Get-RouteBucketNodes bounds it (n
    # `Get-Variable -Name 'z*'` no longer sit in the uncapped general list every carrier reads). Any other name keeps the node general.
    $filings = [System.Collections.Generic.List[object]]::new()
    # r13 pass 2 A6: the width check comes FIRST, before any name can send the command to the general list: a first name the census cannot
    # file ('<U+03A9>*', a non-ASCII head) no longer lets 65+ names skip it and sit in the uncapped general list every carrier reads.
    $operandCount = 0
    foreach ($argument in $arguments) { $operandCount += @(Expand-Operands $argument).Count }
    if ($operandCount -gt $script:routeInfixLimit) {
        $wide = [System.Collections.Generic.List[object]]::new()
        $wide.Add(@{ wide = "a variable command with more than $($script:routeInfixLimit) name patterns ($(Get-AstSnippet $Command 60 -FirstLine))" })
        return , $wide
    }
    foreach ($argument in $arguments) {
        foreach ($operand in @(Expand-Operands $argument)) {
            $constant = Get-ConstantString $operand
            if ($null -eq $constant) { return $null }
            # The same scope cut as the route proof's (Get-VariableRouteBinding), so the filed pattern is the one it compares.
            $bare = $constant -replace '^[A-Za-z]+:', ''
            $filing = Get-RoutePatternFiling $bare
            if ($null -eq $filing) { return $null }
            $filings.Add($filing)
        }
    }
    return , $filings
}

function Get-EngineVariableRoute($Root, [string]$Name) {
    # Get-VariableRouteBinding -SkipEscape, memoized per tree and name (r1 adversary A5); '' at once when the census finds no route node,
    # and read over the census candidates alone otherwise (r2, r1 pass 3 A10).
    $census = Get-RouteCandidates $Root
    if (-not $census.global -and $census.nodes.Count -eq 0) { return '' }
    # r13 pass 1 A4: a variable command with more names than the per-name cap may reach any name; it is read once, not per name.
    if (-not $census.global -and $census.wide) { return $census.wide }
    # r3 (r2 pass 5 A2): the general candidates and this name's own bucket only (Get-RouteCandidates), merged back into tree order.
    $own = $null
    # r5 (pass 6 A2): the buckets are keyed by ASCII names (letters, digits, '_'), compared ordinal-ignore-case, while a route compares by
    # -like; a name outside that alphabet (a Kelvin sign, a dotless i) could -like-match a bucket it does not equal, so it reads every
    # candidate in tree order (census.nodes), the r2 behaviour.
    # r8 (sol r7 P9-A5): the keys are printable ASCII (pass 7 A9 widened them past letters, digits and '_'), so a name is bucketed when it is
    # ASCII: `${c-0001}` is read through its own bucket and the wildcard heads it starts with, not through every candidate in the tree.
    $plainName = $Name -cmatch '^[\x00-\x7F]*$'
    if (-not $script:engineRouteMemo.ContainsKey($Root)) { $script:engineRouteMemo[$Root] = [System.Collections.Generic.Dictionary[string, object]]::new([StringComparer]::OrdinalIgnoreCase) }
    $memo = $script:engineRouteMemo[$Root]
    # r14 (sol r13 pass 3 A1): a name outside the bucket alphabet reads EVERY candidate (census.nodes), so the per-name cap bounds all the
    # name patterns of the tree for it: past the cap its route is unreadable (fail closed), so n such names cannot each compare n patterns.
    if (-not $memo.ContainsKey($Name) -and -not $plainName -and -not $census.global -and $census.patternTotal -gt $script:routeInfixLimit) {
        $memo[$Name] = "more than $($script:routeInfixLimit) variable name patterns that may reach $Name (a name the census cannot file)"
        return $memo[$Name]
    }
    if (-not $memo.ContainsKey($Name) -and $plainName -and -not $census.global) {
        $script:routeInfixOverflow = $false
        $own = Get-RouteBucketNodes $census $Name
        if ($script:routeInfixOverflow) {
            $script:routeInfixOverflow = $false
            $memo[$Name] = "more than $($script:routeInfixLimit) variable: wildcard patterns that may reach $Name"
            return $memo[$Name]
        }
        if ($null -eq $own -and $census.general.Count -eq 0) { return '' }
    }
    if (-not $memo.ContainsKey($Name)) {
        $memo[$Name] = if ($census.global) { [string](Get-VariableRouteBinding $Root $Name -SkipEscape) }
                       elseif (-not $plainName) { [string](Get-VariableRouteBinding $Root $Name -SkipEscape -Nodes $census.nodes) }
                       else { [string](Get-VariableRouteBinding $Root $Name -SkipEscape -Nodes (Merge-RouteCandidates $census $own)) }
    }
    return $memo[$Name]
}

function Get-RouteBucketNodes($Census, [string]$Name) {
    # The census candidates filed for one ASCII name, in tree order and without repeats: its own bucket (byName) and every wildcard-head
    # bucket (byPrefix) whose head the name starts with, or $null when there are none. One probe per leading length up to the longest head.
    $lists = [System.Collections.Generic.List[object]]::new()
    $bucket = $null
    $script:scanCost.routeNodes++
    if ($Census.byName.TryGetValue($Name, [ref]$bucket)) { $lists.Add($bucket) }
    # r10 (sol r9 pass 10 A3): the wildcard heads (and, new, the literal tails of leading-wildcard strings) are read by ONE walk of a
    # character trie along the name, from its start for a head and from its end for a tail, that stops at the first character no key
    # continues with. Each step reads one character: a name of n characters next to a head of n characters costs n steps, not the
    # n(n+1)/2 characters the old probe by Substring(0, length) copied and hashed.
    # r12 (sol r11 pass 14 A3): the head and tail buckets count toward the per-name limit the infix ones already had
    # ($script:routeInfixLimit wildcard patterns in all); past it the name's route is unreadable (fails closed), so n patterns that share
    # a head and miss every name cannot cost each of n names all n of them.
    # r14 (sol r14 pass 1 A2): the name reads the general candidates too (Merge-RouteCandidates), so their patterns start the count: the
    # cap bounds general and filed patterns together (32 general '[z]' and 33 filed 'q*Z?' are 65 for $q0001).
    $patternRead = [int]$Census.generalPatterns
    if ($patternRead -gt $script:routeInfixLimit) { $script:routeInfixOverflow = $true; return $null }
    foreach ($walk in @(@{ trie = $Census.headTrie; reverse = $false }, @{ trie = $Census.tailTrie; reverse = $true })) {
        $node = $walk.trie
        for ($step = 0; $step -lt $Name.Length; $step++) {
            $at = if ($walk.reverse) { $Name.Length - 1 - $step } else { $step }
            $script:scanCost.routeNodes++
            $script:scanCost.routeChars++
            $child = $null
            if (-not $node.next.TryGetValue([string][char]::ToUpperInvariant($Name[$at]), [ref]$child)) { break }
            $node = $child
            if ($null -ne $node.bucket) {
                $lists.Add($node.bucket)
                # r13 pass 1 A4: the patterns filed there, not the commands (one command may file 65 under one head).
                $patternRead += $(if ($Census.patternCounts.ContainsKey($node.bucket)) { $Census.patternCounts[$node.bucket] } else { $node.bucket.Count })
                if ($patternRead -gt $script:routeInfixLimit) { $script:routeInfixOverflow = $true; return $null }
            }
        }
    }
    # r11 (sol r10 pass 11 A7, pass 12 A4): every infix key the name contains, by one Aho-Corasick walk along the name (fail links are
    # amortized over the walk). An out chain stops at the first key already reported, whose own chain was reported with it.
    $infix = $Census.infixTrie
    if ($infix.next.Count -gt 0) {
        $infixRead = $patternRead
        $state = $infix
        $reported = [System.Collections.Generic.HashSet[object]]::new([System.Collections.Generic.ReferenceEqualityComparer]::Instance)
        for ($at = 0; $at -lt $Name.Length; $at++) {
            $edge = [string][char]::ToUpperInvariant($Name[$at])
            $script:scanCost.routeNodes++
            $script:scanCost.routeChars++
            $child = $null
            while (-not $state.next.TryGetValue($edge, [ref]$child) -and -not [object]::ReferenceEquals($state, $infix)) { $script:scanCost.routeNodes++; $state = $state.fail }
            if ($state.next.TryGetValue($edge, [ref]$child)) { $state = $child }
            $hit = if ($null -ne $state.bucket) { $state } else { $state.out }
            while ($null -ne $hit -and $reported.Add($hit)) {
                $script:scanCost.routeNodes++
                $lists.Add($hit.bucket)
                # r11 pass 13 A5: at most $script:routeInfixLimit infix patterns are read for one name; past it the name's route is
                # unreadable (Get-EngineVariableRoute reports it), so patterns that all share their runs cannot cost every name all of them.
                $infixRead += $(if ($Census.patternCounts.ContainsKey($hit.bucket)) { $Census.patternCounts[$hit.bucket] } else { $hit.bucket.Count })
                if ($infixRead -gt $script:routeInfixLimit) { $script:routeInfixOverflow = $true; return $null }
                $hit = $hit.out
            }
        }
    }
    if ($lists.Count -eq 0) { return $null }
    if ($lists.Count -eq 1) { return , $lists[0] }
    $merged = [System.Collections.Generic.List[object]]::new()
    foreach ($list in $lists) { foreach ($node in $list) { $merged.Add($node) } }
    $merged.Sort([System.Comparison[object]]{ param($a, $b) $Census.order[$a].CompareTo($Census.order[$b]) })
    for ($i = $merged.Count - 1; $i -gt 0; $i--) { if ([object]::ReferenceEquals($merged[$i], $merged[$i - 1])) { $merged.RemoveAt($i) } }
    return , $merged
}

function New-RouteTrieNode { return @{ next = [System.Collections.Generic.Dictionary[string, object]]::new([StringComparer]::Ordinal); bucket = $null } }

function Add-RouteTrieBucket($Trie, [string]$Key, $Bucket, [bool]$Reverse) {
    # Files $Bucket at the node $Key ends on (read from its end when $Reverse). Keys are printable ASCII (the census admits no other), so
    # one invariant upper-cased character per edge compares them as the OrdinalIgnoreCase buckets do.
    $node = $Trie
    for ($step = 0; $step -lt $Key.Length; $step++) {
        $at = if ($Reverse) { $Key.Length - 1 - $step } else { $step }
        $edge = [string][char]::ToUpperInvariant($Key[$at])
        $child = $null
        if (-not $node.next.TryGetValue($edge, [ref]$child)) { $child = New-RouteTrieNode; $node.next[$edge] = $child }
        $node = $child
    }
    $node.bucket = $Bucket
}

function Merge-RouteCandidates($Census, $Own) {
    # The census's general candidates and one name's bucket ($Own, or $null), in tree order (census.order), each list already in that order.
    if ($null -eq $Own -or $Own.Count -eq 0) { return , $Census.general }
    $merged = [System.Collections.Generic.List[object]]::new($Census.general.Count + $Own.Count)
    $i = 0; $j = 0
    while ($i -lt $Census.general.Count -or $j -lt $Own.Count) {
        if ($j -ge $Own.Count -or ($i -lt $Census.general.Count -and $Census.order[$Census.general[$i]] -lt $Census.order[$Own[$j]])) { $merged.Add($Census.general[$i]); $i++ }
        else { $merged.Add($Own[$j]); $j++ }
    }
    return , $merged
}

function Get-VariableRoute($Root, [string]$Name) {
    # r3 (r2 pass 5 A2 siblings): Get-VariableRouteBinding without -SkipEscape, through the memoized census route: the route, else the
    # tree's engine-value escape (Get-VariableRouteBinding's own last check), so n receivers no longer walk the whole tree n times.
    $route = Get-EngineVariableRoute $Root $Name
    if ($route) { return $route }
    return (Get-EngineValueEscape $Root)
}

function Test-SingleBindingVariable($Root, [string]$Name) {
    # True when the only thing that binds $Name in the tree is one plain '=' (no parameter, loop variable, data section, multi-target
    # assignment, [ref] or route). Index lookups plus one memoized route walk per name.
    # r21 (adversary pass A1 class): one index record, never a copy of every assignment to the name.
    if ($null -eq (Get-SingleAssignment $Root $Name)) { return $false }
    if ((Get-OtherBindingIndex $Root).ContainsKey($Name)) { return $false }
    return (-not (Get-EngineVariableRoute $Root $Name))
}

function Invoke-ReducePriming($Rhs, $Root, $Visiting, $Memo) {
    # r20 (adversary pass A1): reduce every variable $Rhs rests on (a single plain '=' to a local variable, not yet memoized and not on the
    # reduction in progress), deepest first, by an explicit-stack post-order walk. Each one is then a memo hit for the reduction that
    # follows, so `$v<i> = $v<i-1>` for 20000 links no longer recurses once per link. The values are the ones the recursion would make:
    # the same reducer, the same memo and the same names in progress.
    $stack = [System.Collections.Generic.Stack[object]]::new()
    $seen = [System.Collections.Generic.HashSet[string]]::new([StringComparer]::OrdinalIgnoreCase)
    $order = [System.Collections.Generic.List[object]]::new()
    $isRead = { param($x) $x -is [System.Management.Automation.Language.VariableExpressionAst] -and -not $x.Splatted }
    foreach ($read in @($Rhs.FindAll($isRead, $false))) { $stack.Push(@($read, $false)) }
    while ($stack.Count -gt 0) {
        $frame = $stack.Pop()
        if ($frame[1]) { $order.Add($frame[0]); continue }
        $name = Get-VariableName $frame[0]
        if (@('', 'local') -notcontains $name.scope.ToLowerInvariant()) { continue }
        if ($Memo.ContainsKey($name.name) -or $Visiting.Contains($name.name) -or -not $seen.Add($name.name)) { continue }
        # r21 (adversary pass A1): one index record per name, so a name assigned n times costs one read here, not n (it is rejected,
        # and $seen keeps this walk from asking again).
        $single = Get-SingleAssignment $Root $name.name
        if ($null -eq $single) { continue }
        $stack.Push(@($frame[0], $true))
        foreach ($inner in @($single.Right.FindAll($isRead, $false))) { $stack.Push(@($inner, $false)) }
    }
    $unused = [System.Collections.Generic.HashSet[string]]::new([StringComparer]::OrdinalIgnoreCase)
    foreach ($read in $order) { $null = Get-ReducedTyped $read $Root $Visiting $unused }
}

function Get-ReducedTyped($Ast, $Root, $Visiting, $Deferred) {
    # r20 (adversary pass A1): one nested reduction, held to $script:reduceDepthLimit. `$v0 = 'Get-Date'`, `$v<i> = $v<i-1>` for 20000
    # links and `& $v20000` followed every link by recursion before any was memoized, and the scan died with CallDepthOverflow before its
    # verdict. Past the bound the read has no value and $script:reduceDepthOverflow is set, so the caller fails closed. The check and the
    # count are inline (a try around the body, no wrapper function), so a nested read costs one PowerShell frame, as before the bound.
    if (Test-ReduceDepthExceeded) { return $null }
    $script:reduceDepth++
    try {
    # E1 reduce: Get-ConstantTyped plus single-assignment constant propagation -- a variable whose only binding is one plain '=' of a
    # reducible expression, followed transitively and cycle-safe. r1 adversary A3: a name is in $Visiting only while its own right-hand side
    # is being reduced, so a variable read twice ('function:Get-' + $leaf + $leaf) reduces both times. r1 adversary A5: the expensive
    # single-binding proof of each variable it followed is DEFERRED ($Deferred collects the names); Get-VerifiedReduction runs it once,
    # only for a value it would act on.
    # r5 (pass 6 A6): Get-ConstantTyped is memoized per node, so the constant try at each '+' of a left-deep chain no longer re-walks the
    # left subtree; with the recursion below each node of the chain is folded once and reduced once.
    $script:scanCost.reduceVisits++
    $typed = Get-ConstantTyped $Ast
    # r2 (r1 pass 3 A12): the length limit holds for a literal too, not only for a value this function builds.
    if ($null -ne $typed) { if ($typed.value.Length -gt $script:reducedLengthLimit) { return $null }; return $typed }
    $castToString = $false
    $inner = Get-UnwrappedOperand $Ast ([ref]$castToString)
    $result = $null
    if ($inner -is [System.Management.Automation.Language.BinaryExpressionAst] -and $inner.Operator -eq [System.Management.Automation.Language.TokenKind]::Plus) {
        $left = Get-ReducedTyped $inner.Left $Root $Visiting $Deferred
        $right = Get-ReducedTyped $inner.Right $Root $Visiting $Deferred
        # r2 (r1 pass 3 A12): the length is checked BEFORE the string is built.
        if ($null -ne $left -and $null -ne $right -and $left.kind -eq 'string' -and $left.value.Length + $right.value.Length -le $script:reducedLengthLimit) { $result = @{ value = $left.value + $right.value; kind = 'string' } }
    }
    elseif ($inner -is [System.Management.Automation.Language.BinaryExpressionAst] -and [string]$inner.Operator -eq 'Format') {
        # r1 pass 2 A3: `'{1}{0}:LocalProbe' -f 'nction', 'Fu'` is the string the format makes from reducible parts.
        $format = Get-ReducedTyped $inner.Left $Root $Visiting $Deferred
        $arguments = @(foreach ($operand in @(Expand-Operands $inner.Right)) { Get-ReducedTyped $operand $Root $Visiting $Deferred })
        if ($null -ne $format -and $format.kind -eq 'string' -and @($arguments | Where-Object { $null -eq $_ }).Count -eq 0) {
            # r2 (r1 pass 3 A1): a number is formatted from its typed value, so a specifier ('{0:x}', '{0:D3}') gives what PowerShell gives.
            # r2 (r1 pass 3 A12): the most the format can make is bounded BEFORE it runs; past the limit it has no value.
            if ((Get-FormatLengthBound $format.value $arguments) -le $script:reducedLengthLimit) {
                $values = [object[]]@($arguments | ForEach-Object { if ($_.kind -eq 'number' -and $_.ContainsKey('raw')) { $_.raw } else { $_.value } })
                try { $result = @{ value = [string]::Format([cultureinfo]::InvariantCulture, $format.value, $values); kind = 'string' } } catch { $result = $null }
            }
        }
    }
    elseif ($inner -is [System.Management.Automation.Language.VariableExpressionAst] -and -not $inner.Splatted) {
        $v = Get-VariableName $inner
        if (@('', 'local') -contains $v.scope.ToLowerInvariant()) {
            # r1 pass 2 A7: each variable is reduced ONCE per tree (memo of its value and the variables it rests on), so a chain that reads
            # every link twice ($p<i> = $p<i-1> + $p<i-1>) stays linear.
            if (-not $script:reducedMemo.ContainsKey($Root)) { $script:reducedMemo[$Root] = [System.Collections.Generic.Dictionary[string, object]]::new([StringComparer]::OrdinalIgnoreCase) }
            $memo = $script:reducedMemo[$Root]
            $entry = $null
            # r2 (r1 pass 3 A11): the memo keeps only the DIRECT dependencies (the variables its own right-hand side read); a caller gets the
            # one name, and Test-DeferredBindings walks the dependency graph once per tree, so no set of every ancestor is copied per link.
            if ($memo.TryGetValue($v.name, [ref]$entry)) {
                if ($null -ne $entry.typed) { [void]$Deferred.Add($v.name) }
                # r20 (adversary pass A1): a variable whose reduction passed the depth bound keeps that reason, so every later read of it
                # fails closed too (a bare $null would read as a value built at run time, the declared limit).
                if ($entry.overflow) { $script:reduceDepthOverflow = $true }
                $result = $entry.typed
            }
            elseif ($Visiting.Add($v.name)) {
                $deps = [System.Collections.Generic.HashSet[string]]::new([StringComparer]::OrdinalIgnoreCase)
                $overflowBefore = $script:reduceDepthOverflow
                $script:reduceDepthOverflow = $false
                try {
                    # r21 (adversary pass A1 class): one index record (Get-SingleAssignment), never a copy of every assignment.
                    $single = Get-SingleAssignment $Root $v.name
                    $assignments = @(if ($null -ne $single) { $single })
                    if ($assignments.Count -eq 1) {
                        # r20 (adversary pass A1): the variables this value rests on are reduced first, deepest first, by a loop
                        # (Invoke-ReducePriming), so each link below is a memo hit and a chain of any length costs one nested read per
                        # link of expression nesting, not one per assignment.
                        Invoke-ReducePriming $assignments[0].Right $Root $Visiting $memo
                        $result = Get-ReducedTyped $assignments[0].Right $Root $Visiting $deps
                        # r2 pass 4 A3: a typed target converts the value it stores (`[char]$ch = 102` holds 'f'): [string] and [char] are
                        # applied; any other type constraint leaves the variable without a value.
                        for ($target = $assignments[0].Left; $null -ne $result -and $target -is [System.Management.Automation.Language.AttributedExpressionAst]; $target = $target.Child) {
                            if ($target -isnot [System.Management.Automation.Language.ConvertExpressionAst]) { $result = $null; break }
                            $typeName = $target.Type.TypeName.FullName
                            if ($typeName -match '(?i)^(System\.)?string$') { $result = @{ value = [string]$result.value; kind = 'string' } }
                            elseif ($typeName -match '(?i)^(System\.)?char$') {
                                $asChar = $null
                                try { $asChar = if ($result.kind -eq 'number' -and $result.ContainsKey('raw')) { [string][char]$result.raw } elseif ($result.value.Length -eq 1) { $result.value } else { $null } } catch { $asChar = $null }
                                $result = if ($null -ne $asChar) { @{ value = $asChar; kind = 'string' } } else { $null }
                            }
                            else { $result = $null }
                        }
                    }
                } finally { [void]$Visiting.Remove($v.name) }
                $overflowed = [bool]$script:reduceDepthOverflow
                $script:reduceDepthOverflow = [bool]$overflowBefore -or $overflowed
                $memo[$v.name] = @{ typed = $result; deps = $deps; overflow = $overflowed }
                if ($null -ne $result) { [void]$Deferred.Add($v.name) }
            }
        }
    }
    if ($null -ne $result -and $castToString) { $result = @{ value = $result.value; kind = 'string' } }
    # r1 pass 2 A7: a value this long is no provider path or command name; stop growing it.
    if ($null -ne $result -and ([string]$result.value).Length -gt $script:reducedLengthLimit) { $result = $null }
    return $result
    } finally { $script:reduceDepth-- }
}

function Get-FormatLengthBound([string]$Format, $Arguments) {
    # r2 (r1 pass 3 A12): an upper bound on the length of [string]::Format($Format, $Arguments) computed WITHOUT running it: the literal text,
    # plus for each item the larger of its alignment width and its argument's length (a number with a specifier: its digits, the
    # specifier's own digits as a precision, and room for a sign, separators and an exponent). A bound past the limit means no value.
    # r5 (pass 6 A1): the class is a number read from a regex capture. '\d' also matches every Unicode Nd digit (U+0660 ARABIC-INDIC ZERO), which
    # [long] rejects, and this bound runs outside the caller's catch, so one such digit ended the whole scan before its verdict. Every
    # capture here is now ASCII-only ([0-9]) and read with TryParse, a digit outside ASCII anywhere in the format makes the bound
    # unknown (no value), and anything that still throws makes it unknown too: the bound never aborts the scan.
    if ($Format -match '(?![0-9])\p{Nd}') { return [long]::MaxValue }
    try {
        $bound = [long]$Format.Length
        # r20 (adversary pass 2 A1): the argument list is read ONCE. `@($Arguments)` in the loop copied the whole list twice per format
        # item, so n items over n arguments moved 2n^2 elements, uncounted; formatBoundWork counts each argument and each item read.
        $argumentList = [object[]]@($Arguments)
        $counted = $null -ne $script:scanCost -and $script:scanCost.Contains('formatBoundWork')
        if ($counted) { $script:scanCost.formatBoundWork += $argumentList.Count }
        foreach ($m in [regex]::Matches($Format, '\{([0-9]+)\s*(?:,\s*(-?[0-9]+)\s*)?(?::([^}]*))?\}')) {
            if ($counted) { $script:scanCost.formatBoundWork++ }
            $index = 0
            if (-not [int]::TryParse($m.Groups[1].Value, [System.Globalization.NumberStyles]::None, [cultureinfo]::InvariantCulture, [ref]$index) -or $index -ge $argumentList.Count) { continue }
            $argument = $argumentList[$index]
            $width = [long]([string]$argument.value).Length
            if ($m.Groups[3].Success) {
                foreach ($digits in [regex]::Matches($m.Groups[3].Value, '[0-9]+')) {
                    $precision = 0L
                    if ($digits.Value.Length -gt 6 -or -not [long]::TryParse($digits.Value, [System.Globalization.NumberStyles]::None, [cultureinfo]::InvariantCulture, [ref]$precision)) { return [long]::MaxValue }
                    $width += $precision
                }
                # r11 pass 13 A1: each specifier character may add more than itself. A '%' scales the number by 100 and a per mille sign
                # (U+2030) by 1000, so each adds up to three digits and a group separator besides its own character: 820 of them made
                # 4101 characters from '1'. Eight characters per specifier character bound every one of them.
                $width += 64 + 8 * $m.Groups[3].Value.Length
                # r5 (pass 7 A2): a number under a specifier is printed from its value, not its source text: `{0:F0}` on 1e300 is 301
                # digits, N adds a separator per three digits and % two more digits. A double has at most 309 integer digits, so a number
                # adds room for 309 digits, 103 separators, a sign and a percent shift on top of its own text.
                if ($argument.kind -eq 'number') { $width += 512 }
                # r11 (sol r10 pass 11 A3): a BigInteger (or any number) whose OWN text is long gains one separator per three digits
                # under N or a custom ',' and two digits under P, so the allowance grows with its text: up to its length again.
                if ($argument.kind -eq 'number') { $width += [long]([string]$argument.value).Length }
                # r13 (sol r12 pass 3 A3; pass 2 A4): the binary specifier (B, b) prints log2(10), about 3.33, characters per decimal digit
                # plus a two's-complement sign digit: '{0:B}' -f 1e1300n is 4320 characters from 1301 digits. Four per character of the
                # number's own text bounds it (a fixed-width integer's 64 bits are inside the 512 above).
                if ($argument.kind -eq 'number' -and $m.Groups[3].Value -cmatch '[Bb]') { $width += 4 * [long]([string]$argument.value).Length }
            }
            if ($m.Groups[2].Success) {
                $alignment = 0L
                $magnitude = $m.Groups[2].Value.TrimStart('-')
                if ($magnitude.Length -gt 6 -or -not [long]::TryParse($magnitude, [System.Globalization.NumberStyles]::None, [cultureinfo]::InvariantCulture, [ref]$alignment)) { return [long]::MaxValue }
                $width = [Math]::Max($width, $alignment)
            }
            $bound += $width
        }
        return $bound
    } catch { return [long]::MaxValue }
}

function Test-DeferredBindings($Root, $Deferred) {
    # r2 (r1 pass 3 A11): the single-binding proof of every variable a reduction followed, through the memo's direct dependencies, each
    # name proven once per tree ($script:bindingProofMemo), so a chain of n links costs n proofs however often it is read.
    if (-not $script:bindingProofMemo.ContainsKey($Root)) { $script:bindingProofMemo[$Root] = [System.Collections.Generic.Dictionary[string, bool]]::new([StringComparer]::OrdinalIgnoreCase) }
    $proven = $script:bindingProofMemo[$Root]
    $memo = $null
    [void]$script:reducedMemo.TryGetValue($Root, [ref]$memo)
    # r2 pass 4 A6: the CLOSURE answer of every name (its own proof and all its dependencies'), true or false, is memoized per tree by
    # an iterative post-order walk, so a failing closure read n times is walked once, like a passing one.
    if (-not $script:bindingClosureMemo.ContainsKey($Root)) { $script:bindingClosureMemo[$Root] = [System.Collections.Generic.Dictionary[string, bool]]::new([StringComparer]::OrdinalIgnoreCase) }
    $closure = $script:bindingClosureMemo[$Root]
    foreach ($start in $Deferred) {
        $answer = $false
        if (-not $closure.TryGetValue($start, [ref]$answer)) {
            $stack = [System.Collections.Generic.Stack[object]]::new()
            $stack.Push(@($start, $false))
            $onPath = [System.Collections.Generic.HashSet[string]]::new([StringComparer]::OrdinalIgnoreCase)
            while ($stack.Count -gt 0) {
                $frame = $stack.Pop()
                $name = [string]$frame[0]
                if ($closure.ContainsKey($name)) { continue }
                $entry = $null
                $deps = if ($null -ne $memo -and $memo.TryGetValue($name, [ref]$entry)) { @($entry.deps) } else { @() }
                if (-not $frame[1]) {
                    $ok = $false
                    if (-not $proven.TryGetValue($name, [ref]$ok)) { $ok = [bool](Test-SingleBindingVariable $Root $name); $proven[$name] = $ok }
                    if (-not $ok) { $closure[$name] = $false; continue }
                    [void]$onPath.Add($name)
                    $stack.Push(@($name, $true))
                    # A dependency already on the walk is a cycle the reducer never produces; it is not followed again.
                    foreach ($dep in $deps) { if (-not $closure.ContainsKey($dep) -and -not $onPath.Contains($dep)) { $stack.Push(@($dep, $false)) } }
                    continue
                }
                $all = $true
                foreach ($dep in $deps) { $depAnswer = $true; if ($closure.TryGetValue($dep, [ref]$depAnswer) -and -not $depAnswer) { $all = $false; break } }
                $closure[$name] = $all
                [void]$onPath.Remove($name)
            }
            $answer = $closure[$start]
        }
        if (-not $answer) { return $false }
    }
    return $true
}

function Get-VerifiedReduction($Ast, $Root) {
    # Get-ReducedTyped, then the single-binding proof of every variable it followed; $null when any of them is bound another way.
    # r20 (adversary pass A1): $script:lastReduceOverflow says whether a $null answer is a read past the depth bound (the caller fails
    # closed on it) rather than a value built at run time. It is set last, after the binding proof, which may reduce other operands.
    $deferred = [System.Collections.Generic.HashSet[string]]::new([StringComparer]::OrdinalIgnoreCase)
    $script:reduceDepthOverflow = $false
    $reduced = Get-ReducedTyped $Ast $Root ([System.Collections.Generic.HashSet[string]]::new([StringComparer]::OrdinalIgnoreCase)) $deferred
    $overflowed = [bool]$script:reduceDepthOverflow
    if ($null -ne $reduced -and -not (Test-DeferredBindings $Root $deferred)) { $reduced = $null }
    $script:lastReduceOverflow = $overflowed
    return $reduced
}

function Test-EngineDriveOperand($Ast, $Root) {
    # True when an item or content command's operand reduces to a path on the function:, alias: or variable: drive, or is built only
    # from literals whose fragments can spell one. A path built at run time (a parameter, a command result) is a declared limit.
    if ($null -eq $Ast -or (Test-DataLiteralOperand $Ast)) { return $false }
    foreach ($operand in @(Expand-Operands $Ast)) {
        $deferred = [System.Collections.Generic.HashSet[string]]::new([StringComparer]::OrdinalIgnoreCase)
        $script:reduceDepthOverflow = $false
        $reduced = Get-ReducedTyped $operand $Root ([System.Collections.Generic.HashSet[string]]::new([StringComparer]::OrdinalIgnoreCase)) $deferred
        # r20 (adversary pass A1 sibling): an operand read past the depth bound may be a path on any drive (fail closed).
        if ($null -eq $reduced -and $script:reduceDepthOverflow) { return $true }
        if ($null -ne $reduced) {
            # Only a value on one of the drives needs the single-binding proof; any other value is no origin either way.
            if ($reduced.value -match $script:engineDrivePattern -and (Test-DeferredBindings $Root $deferred)) { return $true }
            continue
        }
        if (Test-FragmentsCanSpell $operand @('function', 'alias', 'variable')) { return $true }
    }
    return $false
}

function Test-AssignmentTargetNode($Node) {
    # True when $Node is what an assignment writes (`${function:X} = ...`), not a read.
    # r18 (sol r17 pass 3 A3 sibling): through the per-node chain memo.
    $p = Get-AttributedOuterParent $Node
    return ($p -is [System.Management.Automation.Language.AssignmentStatementAst] -and [object]::ReferenceEquals((Get-AssignmentTarget $p.Left), $Node))
}

function Get-EngineOrigin($Node) {
    # E1: a label when $Node's value is an engine value, otherwise ''. Engine TYPE expressions ([runspace], [powershell], ...) are not
    # origins here: they keep today's handling (a declared residual, ATTR3-ENGINE-TYPE-CONTAINMENT-1).
    if ($Node -is [System.Management.Automation.Language.VariableExpressionAst]) {
        # r18 (sol r18 pass 2 A2): a splat hands its value to the command as an argument (`Write-Output @Host` emits the host), so a
        # splatted session root or function: / alias: read is the same origin as the plain read; any other splatted variable is not one.
        if ($script:sessionRootVariables -icontains (Get-VariableName $Node).name) { return "the session root $(Get-AstSnippet $Node 160)" }
        if ($Node.VariablePath.UserPath -match '^(?i:function|alias):' -and -not (Test-AssignmentTargetNode $Node)) { return "the provider read $(Get-AstSnippet $Node 160)" }
        return ''
    }
    if ($Node -is [System.Management.Automation.Language.CommandAst]) {
        if (Test-SessionCarrierCommand $Node) { return "the carrier command $(Get-LiteralCommandName $Node)" }
        $itemNames = @(Get-ResolvedCommandNames $Node | Where-Object { $script:engineItemCommands -contains $_ })
        if ($itemNames.Count -gt 0) {
            $root = Get-TreeTop $Node
            foreach ($operand in @(Get-ItemPathOperands $Node $itemNames)) {
                if ($null -ne $operand -and (Test-EngineDriveOperand $operand $root)) { return "the provider command $(Get-LiteralCommandName $Node) on a function:, alias: or variable: path" }
            }
        }
        return ''
    }
    if ($Node -is [System.Management.Automation.Language.MemberExpressionAst] -and -not $Node.Static) {
        $memberName = Get-MemberNameValue $Node.Member
        if ($null -ne $memberName -and @('Module', 'ScriptBlock') -icontains $memberName) { return "the member .$memberName" }
    }
    return ''
}

function Test-VariableParameterElement($Command, $Element, $OwnSpellings) {
    # A parameter that binds a variable (Get-VariableRouteBinding's table, by alias or prefix, or the command's own variable parameters).
    $spelling = $Element.ParameterName
    if (@($OwnSpellings | Where-Object { $_.StartsWith($spelling, [StringComparison]::OrdinalIgnoreCase) }).Count -gt 0) { return $true }
    return (@($script:variableParameterTable | Where-Object {
        $spelling -ieq $_.Alias -or ($spelling.Length -ge $_.Min -and $_.Full.StartsWith($spelling, [StringComparison]::OrdinalIgnoreCase)) }).Count -gt 0)
}

function Get-TypedScriptBlockStoreProblem($Top, [string]$Name, [string]$TypeName, [string]$Text) {
    # '' when every store into the [scriptblock]-typed variable $Name of tree $Top is a script block literal by a plain '=', otherwise the
    # runtime-code reason. r5 (pass 7 A5): a typed target converts EVERY value later stored in it (`[scriptblock]$b = 'Write-Output 7'`, or
    # a second plain `$b = '...'`). r11 (sol r10 pass 12 A2): an assignment is not the only store: Set-Variable, Set-Item on variable:, an
    # alias of either, -OutVariable, a parameter, a loop variable or [ref] store a value the variable converts (a string becomes a script
    # block), so any other binding or route of the variable is runtime code too.
    foreach ($assignment in @(Get-AssignmentsTo $Top $Name)) {
        $script:scanCost.typedStoreWork++
        $castOnTheWay = $false
        $stored = Get-UnwrappedOperand $assignment.Right ([ref]$castOnTheWay) -KeepArray
        if ($assignment.Operator -ne [System.Management.Automation.Language.TokenKind]::Equals -or $castOnTheWay -or
            $stored -isnot [System.Management.Automation.Language.ScriptBlockExpressionAst]) {
            return "runtime code (a value stored in the [$TypeName] variable $Text that is not a script block literal)"
        }
    }
    $otherBinding = $null
    if ((Get-OtherBindingIndex $Top).TryGetValue($Name, [ref]$otherBinding)) { return "runtime code (the [$TypeName] variable $Text is also bound by $(@($otherBinding) -join ', '))" }
    $route = Get-EngineVariableRoute $Top $Name
    if ($route) { return "runtime code (the [$TypeName] variable $Text is also bound by $route)" }
    return ''
}

function Get-EngineRuntimeSite($Node, $Root) {
    # E4: runtime code, and reflection the scan cannot fold, fail closed without an origin. '' when $Node is none of them.
    if ($Node -is [System.Management.Automation.Language.CommandAst]) {
        $names = @(Get-ResolvedCommandNames $Node)
        $label = Get-LiteralCommandName $Node
        # r1 adversary A1 sibling: `& $c $p` whose command name reduces to a constant (`$c = 'Invoke-Expression'`) runs that command.
        if ($names.Count -eq 0 -and $Node.InvocationOperator -ne [System.Management.Automation.Language.TokenKind]::Unknown -and $Node.CommandElements.Count -gt 0) {
            $reducedName = Get-VerifiedReduction $Node.CommandElements[0] (Get-TreeTop $Node)
            # r20 (adversary pass A1): a name read past the depth bound may be any command.
            if ($null -eq $reducedName -and $script:lastReduceOverflow) {
                return "runtime code (a command name the scan cannot reduce: its parts nest or chain deeper than $($script:reduceDepthLimit) reads)"
            }
            if ($null -ne $reducedName -and $reducedName.kind -eq 'string') {
                # r1 pass 2 A4: through the -Prefix values too, as a literal name is (Get-ResolvedCommandNames).
                $script:prefixPeelOverflow = $false
                $names = @(Resolve-NameThroughContext $Node $reducedName.value)
                $label = $reducedName.value
                # r3 (r2 pass 5 A1): a reduced name the -Prefix values peel past the limit may run any command.
                if ($script:prefixPeelOverflow) { $script:prefixPeelOverflow = $false; return "runtime code (a command name the -Prefix values peel into more than $($script:prefixPeelLimit) names)" }
                # r15 (sol r15 pass 1 A2 sibling): a reduced name whose alias closure is past the limit may run any command.
                if ($script:lastResolveOverflow) { return "runtime code (a command name built at run time whose aliases resolve into more than $($script:aliasClosureLimit) names)" }
                # r3 (r2 pass 4 A4): E1 and E5 read a command by its literal name only, so a reduced name that is a carrier, an item or
                # alias command, a variable command or Import-Module (`$cmd = 'Get-' + 'Command'; & $cmd Get-Date`) is an engine use
                # the scan cannot contain: it fails closed here.
                $engineNamed = @($script:sessionCarrierCommands + $script:engineItemCommands + $script:engineItemWriteCommands + $script:itemCommands +
                                 $script:aliasDefiningCommands + $script:variableCommands + @('import-alias', 'ipal'))
                $hit = @($names | Where-Object { $engineNamed -contains $_ }) | Select-Object -First 1
                if ($null -ne $hit) { return "runtime code ($label, a command name built at run time that runs $hit, which the scan reads only by a literal name)" }
            }
            # r5 (pass 6 A1): a command name built ONLY from literals that has no value here (a format the bound leaves unknown, such as
            # `'Invoke-Expressio{0:<U+0660>}' -f 'n'`, a cast over a list, a -join) is fixed by the source text but unreadable, so it may
            # be any command: it fails closed, as an unreadable item path built from literals does. A name that holds a variable or a
            # command is a run-time-built value, the scan's declared limit, and is unchanged.
            elseif ($null -eq $reducedName -and (Test-BuiltFromLiteralsOnly $Node.CommandElements[0])) {
                return "runtime code (a command name built from literals the scan cannot read: $(Get-AstSnippet $Node.CommandElements[0] 160 -FirstLine))"
            }
        }
        # r17 (sol r17 pass 2 A1): a module's custom object (Import-Module / New-Module -AsCustomObject) carries the module's functions as
        # script methods, so every member name may be one (`$m.Definition` hands back a PSScriptMethod whose .Script reaches the module):
        # no member read of it is a data read, and the scan does not follow which object a member read receives. It fails closed here.
        if (@($names | Where-Object { @('import-module', 'ipmo', 'new-module', 'nmo') -contains $_ }).Count -gt 0 -and (Test-AsCustomObjectSwitch $Node)) {
            return "runtime code ($label -AsCustomObject, an object whose members are the module's functions)"
        }
        if (@($names | Where-Object { $script:engineRuntimeCommands -contains $_ }).Count -gt 0) { return "runtime code ($label)" }
        if (@($names | Where-Object { $script:engineBlockCommands -contains $_ }).Count -gt 0) {
            # r1 adversary A1: bind the elements the way the cmdlet does (Get-BoundOperands: names, aliases, prefixes, switches and the positional
            # slots of the parameter set), so a literal block after `-ErrorAction Stop` is the -ScriptBlock and no -FilePath is invented.
            $cmdlet = if (@($names | Where-Object { @('invoke-command', 'icm') -contains $_ }).Count -gt 0) { 'Invoke-Command' }
                      elseif (@($names | Where-Object { @('start-job', 'sajb') -contains $_ }).Count -gt 0) { 'Start-Job' } else { 'Start-ThreadJob' }
            # r1 pass 2 A10: every parameter set the named parameters (switches included) and the positional values fit is judged, since the
            # scan does not choose among them the way the binder does: in each, the literal is the -ScriptBlock (or, coerced, the -FilePath,
            # which names no file the source can supply); a non-literal or a named -FilePath anywhere is runtime code.
            $bound = Get-BoundOperands $Node $cmdlet -AllSets
            if ($bound.problem) { return "runtime code ($label, whose script block the scan cannot bind: $($bound.problem))" }
            $sawLiteralBlock = $false
            foreach ($setNamed in $bound.sets) {
                # A set that binds neither -ScriptBlock nor -FilePath lacks its mandatory code parameter: the binder cannot select it.
                if (-not $setNamed.ContainsKey('ScriptBlock') -and -not $setNamed.ContainsKey('FilePath')) { continue }
                $block = if ($setNamed.ContainsKey('ScriptBlock')) { $setNamed['ScriptBlock'] } else { $setNamed['FilePath'] }
                # r5 (pass 7 A6): a [string] cast on the way (`Start-Job ([string]{.\Fixture.ps1})`) makes the block TEXT, which binds as a
                # -FilePath or is converted back to code at run time: only a block with no cast on the way is a literal.
                $blockCast = $false
                if ((Get-UnwrappedOperand $block ([ref]$blockCast) -KeepArray) -isnot [System.Management.Automation.Language.ScriptBlockExpressionAst] -or $blockCast) {
                    return "runtime code ($label with a script block or file path that is not a script block literal)"
                }
                if ($setNamed.ContainsKey('ScriptBlock')) { $sawLiteralBlock = $true }
                # r2 pass 4 A13: -InitializationScript runs too; anything but a literal block there is runtime code.
                $initCast = $false
                if ($setNamed.ContainsKey('InitializationScript') -and ((Get-UnwrappedOperand $setNamed['InitializationScript'] ([ref]$initCast) -KeepArray) -isnot [System.Management.Automation.Language.ScriptBlockExpressionAst] -or $initCast)) {
                    return "runtime code ($label with an -InitializationScript that is not a script block literal)"
                }
            }
            if (-not $sawLiteralBlock) { return "runtime code ($label with no literal -ScriptBlock in any parameter set)" }
        }
        return ''
    }
    # r1 adversary A1 sibling: a string converted to a script block (`[scriptblock]$p`, `$p -as [scriptblock]`) is runtime code too.
    # r8 (sol r7 P8-A7): the child is read through parentheses and a one-statement pipeline, as the job-argument and typed-store checks read
    # their operands, so `[scriptblock]({ 7 })` keeps the classification of `[scriptblock]{ 7 }`. Only grouping is looked through: a cast, a
    # list, a sub-expression or any command on the way is still not a literal.
    $castChild = if ($Node -is [System.Management.Automation.Language.ConvertExpressionAst]) { Get-GroupedOperand $Node.Child } else { $null }
    if ($Node -is [System.Management.Automation.Language.ConvertExpressionAst] -and (Get-TypeNameText $Node.Type.TypeName) -match $script:engineScriptBlockTypePattern -and
        $castChild -isnot [System.Management.Automation.Language.ScriptBlockExpressionAst]) {
        # r18 (sol r17 pass 3 A3): n stacked conversions each walked down to the variable, up to the assignment and down the left-hand
        # chain again (n x n wrapper links before the typed-store memo); each chain end is now read from a per-node memo.
        $inner = Get-AttributedInner $Node
        $parent = Get-AttributedOuterParent $Node
        $isTarget = $parent -is [System.Management.Automation.Language.AssignmentStatementAst] -and [object]::ReferenceEquals((Get-AssignmentTarget $parent.Left), $inner)
        if (-not $isTarget) { return "runtime code (a conversion to [$((Get-TypeNameText $Node.Type.TypeName))])" }
        # r5 (pass 7 A5): a typed target converts EVERY value later stored in it (`[scriptblock]$b = 'Write-Output 7'`, or a second plain
        # `$b = '...'`), so each assignment to that variable must store a script block literal with a plain '='.
        if ($inner -is [System.Management.Automation.Language.VariableExpressionAst]) {
            # r11 pass 13 A4: the verdict is the same for every typed target of one variable in one tree, so it is read once per tree and
            # name (n `[scriptblock]$b = { 7 }` statements no longer each re-read all n assignments to $b).
            $typedTop = Get-TreeTop $Node
            $typedName = (Get-VariableName $inner).name
            if (-not $script:typedStoreMemo.ContainsKey($typedTop)) { $script:typedStoreMemo[$typedTop] = [System.Collections.Generic.Dictionary[string, string]]::new([StringComparer]::OrdinalIgnoreCase) }
            $typedMemo = $script:typedStoreMemo[$typedTop]
            $typedVerdict = $null
            if (-not $typedMemo.TryGetValue($typedName, [ref]$typedVerdict)) {
                $typedVerdict = Get-TypedScriptBlockStoreProblem $typedTop $typedName ([string](Get-TypeNameText $Node.Type.TypeName)) ([string]$inner.Extent.Text)
                $typedMemo[$typedName] = $typedVerdict
            }
            if ($typedVerdict) { return $typedVerdict }
        }
        else { return "runtime code (a conversion to [$((Get-TypeNameText $Node.Type.TypeName))])" }
    }
    if ($Node -is [System.Management.Automation.Language.BinaryExpressionAst] -and [string]$Node.Operator -eq 'As') {
        $typeOperand = Get-UnwrappedOperand $Node.Right
        if ($typeOperand -isnot [System.Management.Automation.Language.TypeExpressionAst] -or (Get-TypeNameText $typeOperand.TypeName) -match $script:engineScriptBlockTypePattern) {
            return 'runtime code (an -as conversion to a script block, or to a type the scan cannot read)'
        }
    }
    if ($Node -is [System.Management.Automation.Language.InvokeMemberExpressionAst]) {
        $memberName = Get-MemberNameValue $Node.Member
        # r2 (r1 pass 3 A7): a method called by a name the scan cannot read (`$code.$member()`) may be .Invoke or ::Create.
        if ($null -eq $memberName) { return "runtime code (a method call $(Get-AstSnippet $Node.Member 160)() by a name the scan cannot read)" }
        if ($Node.Static) {
            if ($Node.Expression -is [System.Management.Automation.Language.TypeExpressionAst]) {
                if ($memberName -ieq 'Create' -and (Get-TypeNameText $Node.Expression.TypeName) -match $script:engineScriptBlockTypePattern) { return "runtime code ([$((Get-TypeNameText $Node.Expression.TypeName))]::Create)" }
            }
            # A static ::Create on a type the scan cannot read (`$t = [scriptblock]; $t::Create($p)`) may be the script block factory.
            elseif ($memberName -ieq 'Create') { return "runtime code ($(Get-AstSnippet $Node.Expression 160)::Create on a type the scan cannot read)" }
            return ''
        }
        if ($script:engineRuntimeMembers -icontains $memberName) { return "runtime code (.$memberName())" }
        if ($script:engineReflectionMembers -icontains $memberName) {
            $first = @($Node.Arguments) | Select-Object -First 1
            $constant = if ($null -ne $first) { Get-ConstantString $first } else { $null }
            if ($null -eq $constant) {
                if (Test-MemberReceiverMayBeSession $Node $Root) { return "reflection (.$memberName) by a name the scan cannot read, on a receiver that may reach the session-state API" }
            }
            elseif ($script:sessionMemberNames -icontains $constant -or @('Module', 'ScriptBlock') -icontains $constant) { return "reflection (.$memberName('$constant'))" }
        }
    }
    return ''
}

function Get-S4Void {
    # S4 is void everywhere when a function of a -ModulePath module assigns AttrCudaModulePath, or a module routes it.
    if ($null -ne $script:s4Void) { return $script:s4Void }
    $script:s4Void = ''
    $asts = @($script:prefixModuleAsts)
    if ($asts.Count -eq 0) {
        $asts = @($ModulePath | ForEach-Object {
            $t = $null; $e = $null
            $read = Read-ModuleFile $_
            # r12 (sol r12 pass 1 A1 sibling): a module with no physical identity cannot be read, so S4 is void (fail closed).
            if ($null -eq $read.text) { $script:s4Void = "the -ModulePath '$_' crosses more than 32 links or reaches no file" }
            else { [System.Management.Automation.Language.Parser]::ParseInput($read.text, [ref]$t, [ref]$e) }
        })
        if ($script:s4Void) { return $script:s4Void }
    }
    foreach ($moduleAst in $asts) {
        foreach ($assignment in @(Get-AssignmentsTo $moduleAst 'AttrCudaModulePath')) {
            if (Test-InsideFunctionDefinition $assignment) { $script:s4Void = "a -ModulePath module function assigns AttrCudaModulePath (line $($assignment.Extent.StartLineNumber))"; return $script:s4Void }
        }
        # r1 pass 2 A2: a foreach variable, a data section, a multi-target assignment or [ref] binds it as an assignment does.
        $otherTags = $null
        if ((Get-OtherBindingIndex $moduleAst).TryGetValue('AttrCudaModulePath', [ref]$otherTags)) { $script:s4Void = "a -ModulePath module binds AttrCudaModulePath ($(@($otherTags) -join ', '))"; return $script:s4Void }
        $route = Get-VariableRouteBinding $moduleAst 'AttrCudaModulePath' -SkipEscape
        if ($route) { $script:s4Void = "a -ModulePath module may bind AttrCudaModulePath ($route)"; return $script:s4Void }
    }
    return $script:s4Void
}

function Get-ModuleInertShape($Command, $Root) {
    # S4: `& V { <literal> } <args>` runs the literal inside V's module. '' when the literal is MODULE-INERT, otherwise the reason.
    $void = Get-S4Void
    if ($void) { return "the & operator on it while $void" }
    if ($Command.CommandElements.Count -lt 2 -or $Command.CommandElements[1] -isnot [System.Management.Automation.Language.ScriptBlockExpressionAst]) { return 'the & operator on it with no script block literal' }
    $block = $Command.CommandElements[1].ScriptBlock
    foreach ($x in @($block.FindAll({ param($n) $true }, $true))) {
        if ($x -is [System.Management.Automation.Language.AssignmentStatementAst]) {
            foreach ($v in @((Get-AssignmentTarget $x.Left).FindAll({ param($n) $n -is [System.Management.Automation.Language.VariableExpressionAst] }, $true))) {
                if (@('', 'local') -notcontains (Get-VariableName $v).scope.ToLowerInvariant()) { return "the & operator on it with a script block that assigns $(Get-AstSnippet $v 160)" }
            }
        }
        elseif ($x -is [System.Management.Automation.Language.DataStatementAst]) { return 'the & operator on it with a script block that holds a data section' }
        elseif ($x -is [System.Management.Automation.Language.FunctionDefinitionAst]) { return 'the & operator on it with a script block that defines a function' }
        elseif ($x -is [System.Management.Automation.Language.CommandAst]) {
            $name = Get-LiteralCommandName $x
            if ([string]::IsNullOrEmpty($name)) { return 'the & operator on it with a script block that runs a command whose name is not a constant' }
            $names = @(Get-ResolvedCommandNames $x)
            if (@($names | Where-Object { $script:aliasDefiningCommands -contains $_ -or $script:variableCommands -contains $_ }).Count -gt 0) { return "the & operator on it with a script block that runs $name" }
            # r2 (r1 pass 3 A5): an item command on a function:, alias: or variable: path, however the path is built (a reduced
            # `$drive + 'ction:X'` included), defines or reads a function in the module as a FunctionDefinitionAst would.
            $itemReads = @($names | Where-Object { $script:engineItemCommands -contains $_ })
            $itemWrites = @($names | Where-Object { $script:engineItemWriteCommands -contains $_ })
            if ($itemWrites.Count -gt 0 -or $itemReads.Count -gt 0) {
                # r5 (pass 6 A5 sibling): a command that can only READ an item is read by its bound -Path / -LiteralPath operands
                # (Get-ItemPathOperands, which reads every operand when the binding is not readable), as Get-EngineOrigin reads it.
                $operands = if ($itemWrites.Count -eq 0) { @(Get-ItemPathOperands $x $itemReads) }
                            else {
                                # r5 (pass 7 A3 sibling): a value piped into the write is an operand too.
                                $pipedIn = @()
                                if ($x.Parent -is [System.Management.Automation.Language.PipelineAst]) {
                                    $at = Get-ChildPosition $x.Parent.PipelineElements $x
                                    if ($at -gt 0 -and $x.Parent.PipelineElements[$at - 1] -is [System.Management.Automation.Language.CommandExpressionAst]) { $pipedIn = @($x.Parent.PipelineElements[$at - 1].Expression) }
                                }
                                @(@(foreach ($element in @($x.CommandElements | Select-Object -Skip 1)) { if ($element -is [System.Management.Automation.Language.CommandParameterAst]) { $element.Argument } else { $element } }) + $pipedIn)
                            }
                foreach ($operand in $operands) {
                    if ($null -ne $operand -and (Test-EngineDriveOperand $operand $Root)) { return "the & operator on it with a script block that runs $name on a function:, alias: or variable: path" }
                }
            }
            $own = @(foreach ($n in $names) { Get-VariableParameterSpellings $n })
            foreach ($element in @($x.CommandElements | Where-Object { $_ -is [System.Management.Automation.Language.CommandParameterAst] })) {
                if (Test-VariableParameterElement $x $element $own) { return "the & operator on it with a script block that passes -$($element.ParameterName)" }
            }
        }
        elseif ($x -is [System.Management.Automation.Language.StringConstantExpressionAst] -or $x -is [System.Management.Automation.Language.ExpandableStringExpressionAst]) {
            if (([string]$x.Value) -match $script:engineDrivePattern) { return 'the & operator on it with a script block that names a function:, alias: or variable: path' }
        }
        elseif ($x -is [System.Management.Automation.Language.VariableExpressionAst]) {
            if ($x.VariablePath.UserPath -match '^(?i:function|alias|variable):') { return "the & operator on it with a script block that reads $(Get-AstSnippet $x 160)" }
            # r1 pass 2 A2: any scope-qualified variable (`foreach ($script:AttrCudaModulePath in ...)`, a read of $script:x) or a splat.
            if (@('', 'local') -notcontains (Get-VariableName $x).scope.ToLowerInvariant()) { return "the & operator on it with a script block that names $(Get-AstSnippet $x 160)" }
            if ($x.Splatted) { return 'the & operator on it with a script block that splats' }
        }
        elseif ($x -is [System.Management.Automation.Language.ConvertExpressionAst] -and (Get-TypeNameText $x.Type.TypeName) -ieq 'ref') {
            return 'the & operator on it with a script block that takes a [ref]'
        }
        elseif ($x -is [System.Management.Automation.Language.MemberExpressionAst]) {
            if ($null -eq (Get-MemberNameValue $x.Member)) { return 'the & operator on it with a script block that holds a member it cannot fold' }
        }
        $site = Get-EngineRuntimeSite $x $Root
        if ($site) { return "the & operator on it with a script block that holds $site" }
    }
    $route = Get-VariableRouteBinding $block 'AttrCudaModulePath' -SkipEscape
    if ($route) { return "the & operator on it with a script block that may bind AttrCudaModulePath ($route)" }
    return ''
}

function Test-EngineS2($Node, $Root) {
    # S2: ${function:X} in a .ps1 that defines X, flowing only into arguments of functions that same file defines.
    $file = [string]$Root.Extent.File
    if (-not $file -or [IO.Path]::GetExtension($file) -ine '.ps1') { return $false }
    if ($Node.VariablePath.UserPath -notmatch '^(?i:function):(.*)$') { return $false }
    $readName = Get-BareCommandName (Get-ProviderLeaf $Matches[1])
    # Memoized per tree (r1 adversary A5): one walk however many ${function:X} reads the file holds.
    $defined = Get-DefinedFunctionNameSet $Root
    if (-not $defined.Contains($readName)) { return $false }
    # r18 (sol r18 pass 1 A1): defining X SOMEWHERE in the file does not make ${function:X} read that definition. One in a branch that
    # does not run, after the read or in a function never called leaves the read to an imported module's X: a module-bound script block
    # whose .Module reaches the module's session. The read name needs what the recipient needs (Test-DefinedBeforeIn): a definition
    # that is a direct statement of a named block enclosing the read and ends before it, and no function: drive write of the name.
    $readDefinition = Get-DefinitionBefore $readName $Node
    if ($null -eq $readDefinition) { return $false }
    $readWrites = Get-ProviderFunctionWrites $Root
    if ($readWrites.Contains('*') -or $readWrites.Contains($readName)) { return $false }
    # r18 (sol r18 pass 2 A1): a module imported from a script lands in the script's scope and replaces a function the file defined
    # (`function Probe { 7 }; Import-Module M -Force; Take ${function:Probe}` reads M's Probe, a module-bound block), and so may one a
    # dot-sourced script imports or defines. An import is harmless only as a top-level statement that ends before the definition
    # starts (it runs first, and the definition replaces what it imported); any other import or dot-source leaves S2 unproven. The
    # recipient's definition is held to the same test (Test-EngineS2Walk).
    if (-not (Test-ImportsPrecede $Root $readDefinition)) { return $false }
    # r17 (sol r17 pass 1 A2 sibling): the walk from a node depends only on the node and the tree (the recipient is read from the command the
    # walk reaches), so every node it passes is memoized per tree and n nested ${function:X} reads cost n links, not n(n+1)/2.
    if (-not $script:engineS2Memo.ContainsKey($Root)) { $script:engineS2Memo[$Root] = [System.Collections.Generic.Dictionary[object, object]]::new([System.Collections.Generic.ReferenceEqualityComparer]::Instance) }
    $memo = $script:engineS2Memo[$Root]
    $visited = [System.Collections.Generic.List[object]]::new()
    $verdict = [bool](Test-EngineS2Walk $Node $Root $defined $memo $visited)
    foreach ($v in $visited) { $memo[$v] = $verdict }
    return $verdict
}
$script:engineS2Memo = [System.Collections.Generic.Dictionary[object, object]]::new([System.Collections.Generic.ReferenceEqualityComparer]::Instance)

$script:treeImportSites = [System.Collections.Generic.Dictionary[object, object]]::new([System.Collections.Generic.ReferenceEqualityComparer]::Instance)

function Get-TreeImportSites($Root) {
    # r18 (sol r18 pass 2 A1): @{ nested; lastEnd } for the commands in the tree that import a module's functions into the caller's scope
    # (Import-Module, ipmo, New-Module, nmo, Import-PSSession, ipsn, by name or through an alias the tree defines) or dot-source anything
    # (the sourced script runs in this scope). nested: one of them is not a top-level statement of the file (`Import-Module ...` or
    # `$x = Import-Module ...` directly in its body), so when it runs is not fixed by its place; lastEnd: the end offset of the last
    # top-level one. One walk per tree.
    $known = $null
    if ($script:treeImportSites.TryGetValue($Root, [ref]$known)) { return $known }
    $importNames = @('import-module', 'ipmo', 'new-module', 'nmo', 'import-pssession', 'ipsn')
    $sites = @{ nested = $false; lastEnd = -1 }
    foreach ($command in @($Root.FindAll({ param($x) $x -is [System.Management.Automation.Language.CommandAst] }, $true))) {
        $script:scanCost.treeWalkWork++
        $dotSourced = $command.InvocationOperator -eq [System.Management.Automation.Language.TokenKind]::Dot
        if (-not $dotSourced -and @(Get-ResolvedCommandNames $command | Where-Object { $importNames -contains $_ }).Count -eq 0) { continue }
        $statement = $command.Parent
        if ($statement -is [System.Management.Automation.Language.PipelineAst] -and $statement.Parent -is [System.Management.Automation.Language.AssignmentStatementAst]) { $statement = $statement.Parent }
        $topLevel = $null -ne $statement -and $statement.Parent -is [System.Management.Automation.Language.NamedBlockAst] -and [object]::ReferenceEquals($statement.Parent.Parent, $Root)
        if (-not $topLevel) { $sites.nested = $true; break }
        if ($command.Extent.EndOffset -gt $sites.lastEnd) { $sites.lastEnd = $command.Extent.EndOffset }
    }
    $script:treeImportSites[$Root] = $sites
    return $sites
}

function Test-ImportsPrecede($Root, $Definition) {
    # r18 (sol r18 pass 2 A1): $true when no import or dot-source in the tree can replace $Definition: each is a top-level statement that
    # ends before the definition starts (Get-TreeImportSites).
    $sites = Get-TreeImportSites $Root
    return (-not $sites.nested -and $sites.lastEnd -le $Definition.Extent.StartOffset)
}

function Get-DefinitionBefore([string]$Bare, $At) {
    # The definition Test-DefinedBeforeIn proves, or $null. r18 (sol r18 pass 2 A1): the caller also holds imports to it.
    # r19 pass 1 A3: the one IN FORCE when $At runs, the qualifying definition that starts last (`function P { 3 }; Import-Module U;
    # function P { 7 }; Take ${function:P}` reads the second, which the import precedes). The first one, already superseded, made S2
    # compare the import with a definition that no longer answers.
    $definitions = $null
    if (-not (Get-NamedBlockFunctionDefinitions (Get-TreeTop $At)).TryGetValue($Bare, [ref]$definitions)) { return $null }
    if ($definitions.Count -gt $script:routeInfixLimit) { return $null }
    $inForce = $null
    foreach ($definition in $definitions) {
        $script:scanCost.treeWalkWork++
        if ($definition.Extent.EndOffset -le $At.Extent.StartOffset -and (Test-ExtentEncloses $definition.Parent $At) -and
            ($null -eq $inForce -or $definition.Extent.StartOffset -gt $inForce.Extent.StartOffset)) { $inForce = $definition }
    }
    return $inForce
}

function Test-DefinedBeforeIn([string]$Bare, $At) {
    # True when a function named $Bare is defined as a DIRECT statement of a named block that encloses $At (the file's, or an enclosing
    # function's) and ends before $At starts: a definition in a branch, in another function's body or after $At may not exist when $At
    # runs. Answered from the tree's index of such definitions (Get-NamedBlockFunctionDefinitions, r14); past $script:routeInfixLimit
    # direct definitions of one name it is not proven (fail closed). r18 (sol r18 pass 1 A1): shared by S2's recipient and its read name.
    $definitions = $null
    if (-not (Get-NamedBlockFunctionDefinitions (Get-TreeTop $At)).TryGetValue($Bare, [ref]$definitions)) { return $false }
    if ($definitions.Count -gt $script:routeInfixLimit) { return $false }
    foreach ($definition in $definitions) {
        $script:scanCost.treeWalkWork++
        if ($definition.Extent.EndOffset -le $At.Extent.StartOffset -and (Test-ExtentEncloses $definition.Parent $At)) { return $true }
    }
    return $false
}

function Test-EngineS2Walk($Start, $Root, $defined, $Memo, $Visited) {
    # Test-EngineS2's walk from $Start (r17: each node it passes is added to $Visited, and a node already in $Memo answers for the rest).
    $node = $Start
    while ($true) {
        $script:scanCost.flowWalkWork++
        $known = $null
        if ($Memo.TryGetValue($node, [ref]$known)) { return [bool]$known }
        $Visited.Add($node)
        $parent = $node.Parent
        if ($parent -is [System.Management.Automation.Language.ParenExpressionAst] -or $parent -is [System.Management.Automation.Language.ArrayLiteralAst] -or
            $parent -is [System.Management.Automation.Language.SubExpressionAst] -or $parent -is [System.Management.Automation.Language.ArrayExpressionAst]) { $node = $parent; continue }
        # r16 (sol r15 pass 4 A4 sibling): an error-stream redirection (`2>$null`) leaves the read where it was; only an Output/All one moves it.
        if ($parent -is [System.Management.Automation.Language.CommandExpressionAst] -and -not (Test-RedirectionMovesOutput $parent.Redirections)) { $node = $parent; continue }
        if ($parent -is [System.Management.Automation.Language.PipelineAst] -and $parent.PipelineElements.Count -eq 1) { $node = $parent; continue }
        if ($parent -is [System.Management.Automation.Language.StatementBlockAst] -and ($parent.Parent -is [System.Management.Automation.Language.SubExpressionAst] -or
                                                                                   $parent.Parent -is [System.Management.Automation.Language.ArrayExpressionAst])) { $node = $parent; continue }
        # r2 (r1 pass 3 A4): `-Block:${function:X}` puts the read under the parameter element; the command is the one above it.
        if ($parent -is [System.Management.Automation.Language.CommandParameterAst] -and [object]::ReferenceEquals($parent.Argument, $node) -and
            $parent.Parent -is [System.Management.Automation.Language.CommandAst]) { $node = $parent; continue }
        if ($parent -is [System.Management.Automation.Language.CommandAst] -and $parent.InvocationOperator -eq [System.Management.Automation.Language.TokenKind]::Unknown -and
            (Get-ChildPosition $parent.CommandElements $node) -gt 0) {
            $name = Get-LiteralCommandName $parent
            if ([string]::IsNullOrEmpty($name)) { return $false }
            # r2 (r1 pass 3 A3): a module-qualified name (`Microsoft.PowerShell.Utility\Write-Output`) never runs a function a .ps1 defines.
            if ($name.Contains('\')) { return $false }
            $bare = Get-BareCommandName $name
            # r2 pass 4 A2: the recipient is defined as a DIRECT statement of a named block that encloses the call (the file's, or the
            # enclosing function's), BEFORE the call -- a definition in a branch, in another function's body or after the call may not
            # exist when the call runs, and then a session command of that name receives it. (pass 4 A8: a helper function defined in
            # the same function body as the call counts.)
            # r14 (sol r13 pass 3 A4 = pass 2 A3): answered from the tree's index of such definitions by name (one walk per tree), not by
            # walking the call's ancestors: a definition counts when it ends before the call and its named block encloses the call (by
            # extent), so n S2 reads nested n blocks deep cost one comparison per definition of the recipient's name, not n links each.
            # Past $script:routeInfixLimit direct definitions of one name the recipient is not proven (fail closed).
            # r18 (sol r18 pass 1 A1 sibling): shared with the read name (Get-DefinitionBefore); pass 2 A1: no import may replace it.
            $recipientDefinition = Get-DefinitionBefore $bare $parent
            if ($null -eq $recipientDefinition -or -not (Test-ImportsPrecede (Get-TreeTop $parent) $recipientDefinition)) { return $false }
            # r11 (sol r10 pass 12 A1): a recipient the file writes, renames, removes or clears through the function: drive (or a function:
            # write the scan cannot read, '*') may not be the file's own function when the call runs: the stock command may receive it.
            $writes = Get-ProviderFunctionWrites $Root
            if ($writes.Contains('*') -or $writes.Contains($bare)) { return $false }
            return ($defined.Contains($bare) -and @(Get-ResolvedCommandNames $parent | Where-Object { $_ -ne $bare }).Count -eq 0)
        }
        return $false
    }
}

function Get-EngineFlow($Node, $Root, [switch]$Read) {
    # E2: '' when the value of $Node is CONTAINED (S1 tested in place, a data member chain, S3 a single-binding variable whose every read
    # is contained, S4 for a read), otherwise the escape shape.
    # r15 (sol r15 pass 2 A4): a carrier command's own redirection (`if (Get-Command Get-Date > 'capture.txt') {}`) sends its value to the
    # redirection target before any test or discard reads it, as a redirection on a command expression does (below).
    # r16 (sol r15 pass 4 A4): only a redirection of the Output (or All) stream moves the value (Test-RedirectionMovesOutput); `2>$null`
    # and `2>&1` leave it where it was, so `$null = Get-Command Get-Date 2>$null` is still the S1 discard.
    if ($Node -is [System.Management.Automation.Language.CommandAst] -and (Test-RedirectionMovesOutput $Node.Redirections)) { return 'a redirection' }
    # r17 (sol r17 pass 1 A2): the walk from a node depends only on the node, the tree and -Read, so every node a walk passes is memoized with
    # its answer (per tree and per -Read) and a later walk stops at the first memoized node: n nested carriers cost n links, not n(n+1)/2.
    if (-not $script:engineFlowMemo.ContainsKey($Root)) {
        $script:engineFlowMemo[$Root] = @{
            read  = [System.Collections.Generic.Dictionary[object, object]]::new([System.Collections.Generic.ReferenceEqualityComparer]::Instance)
            value = [System.Collections.Generic.Dictionary[object, object]]::new([System.Collections.Generic.ReferenceEqualityComparer]::Instance) }
    }
    $memo = $script:engineFlowMemo[$Root][$(if ($Read) { 'read' } else { 'value' })]
    $visited = [System.Collections.Generic.List[object]]::new()
    $shape = Get-EngineFlowWalk $Node $Root $Read.IsPresent $memo $visited
    foreach ($v in $visited) { $memo[$v] = $shape }
    return $shape
}
$script:engineFlowMemo = [System.Collections.Generic.Dictionary[object, object]]::new([System.Collections.Generic.ReferenceEqualityComparer]::Instance)

function Get-EngineFlowWalk($Start, $Root, [bool]$Read, $Memo, $Visited) {
    # Get-EngineFlow's walk from $Start (r17: each node it passes is added to $Visited, and a node already in $Memo answers for the rest).
    $node = $Start
    while ($true) {
        $script:scanCost.flowWalkWork++
        $known = $null
        if ($Memo.TryGetValue($node, [ref]$known)) { return $known }
        $Visited.Add($node)
        $parent = $node.Parent
        if ($null -eq $parent) { return 'the output of the script' }
        if ($parent -is [System.Management.Automation.Language.MemberExpressionAst] -and [object]::ReferenceEquals($parent.Expression, $node)) {
            for ($chain = $parent; $true; $chain = $chain.Parent) {
                $memberName = Get-MemberNameValue $chain.Member
                # r2 pass 4 A10: a CALL of a data-named member (`$m.Definition()`, an exported script method) is not a data read.
                if ($chain.Static -or $chain -is [System.Management.Automation.Language.InvokeMemberExpressionAst] -or $null -eq $memberName -or
                    $script:engineDataMembers -inotcontains $memberName) { return "the member $(Get-AstSnippet $chain.Member 160)" }
                if (-not ($chain.Parent -is [System.Management.Automation.Language.MemberExpressionAst] -and [object]::ReferenceEquals($chain.Parent.Expression, $chain))) { return '' }
            }
        }
        if ($parent -is [System.Management.Automation.Language.ParenExpressionAst]) { $node = $parent; continue }
        if ($parent -is [System.Management.Automation.Language.CommandExpressionAst]) {
            if (Test-RedirectionMovesOutput $parent.Redirections) { return 'a redirection' }
            $node = $parent; continue
        }
        if ($parent -is [System.Management.Automation.Language.PipelineAst]) {
            $elements = $parent.PipelineElements
            $i = Get-ChildPosition $elements $node
            if ($i -ge 0 -and $i -lt $elements.Count - 1) {
                $next = $elements[$i + 1]
                # r1 pass 2 A1: only the stock Out-Null discards -- not a function, module function or alias the scan sees named Out-Null.
                # r2 pass 4 A11: a common switch (`Out-Null -Verbose`, `-Debug:$false`) leaves it the discard; a value, a splat or a
                # parameter that binds a variable does not.
                # r5 (pass 6 A4): the elements are read as Out-Null binds them (Get-BoundOperands), so a separated value (`-ErrorAction
                # Stop`) is the parameter's value like the colon form, not an extra element; a splat, a repeat, an unknown parameter or a
                # stray positional value is a binding problem. Every value or switch argument must still be a constant and no parameter
                # may bind a variable.
                # r16 (sol r16 pass 1 A3): PowerShell runs `<expression> | Out-Null` (two elements, the first an expression, the command the
                # stock Out-Null, named or run by `&`) as a discard of the expression's value without binding Out-Null: a refused
                # `-OutBuffer:-1`, an `-InputObject` or an unknown parameter does not stop it, and -OutVariable / -PipelineVariable capture
                # nothing. So that shape is the S1 discard whatever its arguments are (each argument is still scanned as its own node).
                # A command-first or longer pipeline binds Out-Null, as read below.
                if ($i -eq 0 -and $elements.Count -eq 2 -and $elements[0] -is [System.Management.Automation.Language.CommandExpressionAst] -and
                    $next -is [System.Management.Automation.Language.CommandAst] -and
                    ($next.InvocationOperator -eq [System.Management.Automation.Language.TokenKind]::Unknown -or
                     $next.InvocationOperator -eq [System.Management.Automation.Language.TokenKind]::Ampersand) -and (Test-StockOutNull $next $Root)) { return '' }
                $inertTail = $false
                # r14 (sol r13 pass 3 A6): a switch value the binder converts (Test-SwitchValueConvertible: `-Verbose:(- 1)`, `-db:(+ 1)`) is
                # an inert constant too, though it has no string form. r14 pass 1 A4: only on an element bound to a SWITCH parameter
                # (Get-BoundOperands' switchElements); `-OutBuffer:(+ 2147483648L)` binds an Int32 and is refused there.
                $outNullBound = if ($next -is [System.Management.Automation.Language.CommandAst]) { Get-BoundOperands $next 'Out-Null' } else { $null }
                if ($null -ne $outNullBound -and -not $outNullBound.problem) {
                    $inertTail = @($next.CommandElements | Select-Object -Skip 1 | Where-Object {
                        if ($_ -is [System.Management.Automation.Language.CommandParameterAst]) {
                            # r16 (sol r15 pass 3 A4): a value the safe evaluator reads (`-OutBuffer:([int]2)`) on a VALUE parameter is
                            # inert too: Get-BoundOperands has already converted and validated it for the parameter (a refused one is a
                            # binding problem above).
                            (Test-VariableParameterElement $next $_ @()) -or ($null -ne $_.Argument -and $null -eq (Get-ConstantString $_.Argument) -and
                                                                             -not ($outNullBound.switchElements.Contains($_) -and (Test-SwitchValueConvertible $_.Argument)) -and
                                                                             $null -eq (Get-SignedNumber $_.Argument) -and
                                                                             -not (-not $outNullBound.switchElements.Contains($_) -and $null -ne (Get-SafeConstantValue $_.Argument)))
                        } else { $null -eq (Get-ConstantString $_) -and $null -eq (Get-SignedNumber $_) -and $null -eq (Get-SafeConstantValue $_) } }).Count -eq 0
                    # r14 (sol r14 pass 2 A2): a number on a VALUE parameter (`-OutBuffer:(+ 1)`, `-ob:(+ 1)`, `-OutBuffer (+ 1)`) is inert too:
                    # Get-BoundOperands has already converted it to the parameter's type (a value the type cannot hold is a binding problem).
                    # r14 (sol r14 pass 2 A3): an Out-Null given -InputObject (named, or bound by position) has no parameter left for the
                    # pipeline value (InputObjectNotBound), so it receives and discards nothing: no discard.
                    if ($outNullBound.named.ContainsKey('InputObject')) { $inertTail = $false }
                }
                if ($i + 1 -eq $elements.Count - 1 -and $next -is [System.Management.Automation.Language.CommandAst] -and $inertTail -and
                    $next.InvocationOperator -eq [System.Management.Automation.Language.TokenKind]::Unknown -and (Test-StockOutNull $next $Root)) { return '' }
                return "a pipeline into $(Get-AstSnippet $next 160 -FirstLine)"
            }
            $node = $parent; continue
        }
        if ($parent -is [System.Management.Automation.Language.StatementBlockAst]) {
            if ($parent.Parent -is [System.Management.Automation.Language.SubExpressionAst] -or $parent.Parent -is [System.Management.Automation.Language.ArrayExpressionAst]) { $node = $parent.Parent; continue }
            return 'the output of a block'
        }
        if ($parent -is [System.Management.Automation.Language.NamedBlockAst]) { return 'the output of a function or script' }
        if ($parent -is [System.Management.Automation.Language.ConvertExpressionAst]) {
            if (@('bool', 'void', 'System.Boolean', 'System.Void') -icontains $parent.Type.TypeName.FullName) { return '' }
            $node = $parent; continue
        }
        if ($parent -is [System.Management.Automation.Language.UnaryExpressionAst]) {
            if (@('Not', 'Exclaim') -contains [string]$parent.TokenKind) { return '' }
            return "an operand of $($parent.TokenKind)"
        }
        if ($parent -is [System.Management.Automation.Language.BinaryExpressionAst]) {
            # r1 adversary A2: only `$null -eq <value>` is a boolean test. With the value on the LEFT a collection is FILTERED
            # (`@(Get-Command X) -ne $null` hands back the CommandInfo), so that order flows the value on.
            # r2 pass 5 A5: -and, -or and -xor hand on only a boolean; their operands are tested in place.
            if (@('And', 'Or', 'Xor') -contains [string]$parent.Operator) { return '' }
            $leftValue = Get-UnwrappedOperand $parent.Left
            if (@('Ieq', 'Ine', 'Ceq', 'Cne') -contains [string]$parent.Operator -and [object]::ReferenceEquals($parent.Right, $node) -and
                $leftValue -is [System.Management.Automation.Language.VariableExpressionAst] -and $leftValue.VariablePath.UserPath -ieq 'null') { return '' }
            return "an operand of -$($parent.Operator)"
        }
        if ($parent -is [System.Management.Automation.Language.IfStatementAst]) {
            if (Test-IfClauseCondition $parent $node) { return '' }
            return 'the output of an if statement'
        }
        if (($parent -is [System.Management.Automation.Language.WhileStatementAst] -or $parent -is [System.Management.Automation.Language.DoWhileStatementAst] -or
             $parent -is [System.Management.Automation.Language.DoUntilStatementAst]) -and [object]::ReferenceEquals($parent.Condition, $node)) { return '' }
        if ($parent -is [System.Management.Automation.Language.AssignmentStatementAst] -and [object]::ReferenceEquals($parent.Right, $node)) {
            # r1 pass 2 A1: an assignment used as a VALUE (`Write-Output ($null = Get-Command X)`, `if ($c = ...)`) hands the value on too.
            if ($parent.Parent -isnot [System.Management.Automation.Language.StatementBlockAst] -and $parent.Parent -isnot [System.Management.Automation.Language.NamedBlockAst]) {
                return "an assignment used as a value ($(Get-AstSnippet $parent.Parent 160 -FirstLine))"
            }
            $target = Get-AssignmentTarget $parent.Left
            if ($target -is [System.Management.Automation.Language.VariableExpressionAst] -and $target.VariablePath.UserPath -ieq 'null') { return '' }
            if (-not $Read -and $parent.Operator -eq [System.Management.Automation.Language.TokenKind]::Equals -and $target -is [System.Management.Automation.Language.VariableExpressionAst] -and
                -not $target.Splatted -and @('', 'local') -contains (Get-VariableName $target).scope.ToLowerInvariant()) {
                return (Get-EngineVariableShape $parent $target $Root)
            }
            return "an assignment to $(Get-AstSnippet $parent.Left 160)"
        }
        if ($parent -is [System.Management.Automation.Language.CommandAst]) {
            $index = Get-ChildPosition $parent.CommandElements $node
            if ($index -eq 0 -and $parent.InvocationOperator -ne [System.Management.Automation.Language.TokenKind]::Unknown) {
                if ($Read -and $parent.InvocationOperator -eq [System.Management.Automation.Language.TokenKind]::Ampersand) { return (Get-ModuleInertShape $parent $Root) }
                return "the $($parent.InvocationOperator) operator on it"
            }
            return "an argument of $(Get-AstSnippet $parent 160 -FirstLine)"
        }
        if ($parent -is [System.Management.Automation.Language.CommandParameterAst]) { return "the argument of -$($parent.ParameterName)" }
        return "a $($parent.GetType().Name)"
    }
}

function Get-EngineVariableShape($Assignment, $Target, $Root) {
    # S3: a plain '=' to a variable nothing else binds, whose every read is a data member chain, the command element of an S4 call, or an
    # S1 test. '' when it holds, otherwise the escape shape.
    $name = (Get-VariableName $Target).name
    # r21 (adversary pass A1 class): the count from the index, never a copy of every assignment (n stores to one name each checked).
    if ((Get-AssignmentCount $Root $name) -ne 1) { return "`$$name, which is assigned more than once" }
    # Variable parameters are read by the route model below (Get-PsScriptRootRebinding's precedent): Get-OtherBindings would count a native
    # tool's `-o $out` against every name. Both lookups are per-tree indexes / memos (r1 adversary A5).
    $other = $null
    if ((Get-OtherBindingIndex $Root).TryGetValue($name, [ref]$other)) { return "`$$name, which another binding also reaches ($(@($other) -join ', '): a parameter, a loop variable, a data section, a multi-target assignment or [ref])" }
    $route = Get-EngineVariableRoute $Root $name
    if ($route) { return "`$$name, which $route may also bind" }
    foreach ($read in @(Get-VariableReads $Root $name)) {
        if ([object]::ReferenceEquals($read, $Target)) { continue }
        $shape = Get-EngineFlow $read $Root -Read
        if ($shape) { return "`$$name, read at line $($read.Extent.StartLineNumber) as $shape" }
    }
    return ''
}

function Get-EngineValueEscape($Root) {
    # E3: '' when every engine value in the tree is contained and it holds no runtime code (E4), otherwise the first escape. One walk.
    if ($script:engineEscapes.ContainsKey($Root)) { return $script:engineEscapes[$Root] }
    $script:engineEscapes[$Root] = ''
    $reason = ''
    $all = @($Root.FindAll({ param($x) $true }, $true))
    foreach ($n in $all) {
        $site = Get-EngineRuntimeSite $n $Root
        if ($site) { $reason = "$site at line $($n.Extent.StartLineNumber), whose effect this scan cannot read"; break }
    }
    if (-not $reason) {
        foreach ($n in $all) {
            $origin = Get-EngineOrigin $n
            if (-not $origin) { continue }
            $shape = ''
            if ($n -is [System.Management.Automation.Language.CommandAst]) {
                # r1 pass 2 A1: a splat may carry a variable parameter (@{ OutVariable = 'c' }).
                if (@($n.CommandElements | Where-Object { $_ -is [System.Management.Automation.Language.VariableExpressionAst] -and $_.Splatted }).Count -gt 0) { $shape = 'a splat, which may bind a variable parameter' }
                $own = @(foreach ($resolved in @(Get-ResolvedCommandNames $n)) { Get-VariableParameterSpellings $resolved })
                foreach ($element in @($n.CommandElements | Where-Object { $_ -is [System.Management.Automation.Language.CommandParameterAst] })) {
                    if ($shape) { break }
                    if (Test-VariableParameterElement $n $element $own) { $shape = "the variable parameter -$($element.ParameterName)"; break }
                }
            }
            if (-not $shape -and $n -is [System.Management.Automation.Language.VariableExpressionAst] -and (Test-EngineS2 $n $Root)) { continue }
            if (-not $shape) { $shape = Get-EngineFlow $n $Root }
            if ($shape) { $reason = "an engine value escapes its containment ($origin at line $($n.Extent.StartLineNumber) reaches $shape), so it may reach a module's session state"; break }
        }
    }
    # r20 (adversary pass A2): kept bounded, since every receiver, route and call in the tree may quote it.
    $reason = Get-BoundedReason $reason
    $script:engineEscapes[$Root] = $reason
    return $reason
}

function Get-LiteralTextSummary($Ast) {
    # r5 (pass 7 A1): for an expression built only from literals, @{ hit; match; head; tail } -- whether its text holds 'PSDefault' or
    # 'ParameterValues', and its first and last 15 characters -- WITHOUT building the text, memoized per node, so every '+' node of a long
    # chain is summarized once (a hit across a '+' is found in the left tail joined to the right head). $null when it holds a variable,
    # a command or a script block (a run-time-built value, the declared limit).
    $memoized = $null
    if ($script:literalTextMemo.TryGetValue($Ast, [ref]$memoized)) { return $memoized }
    # r20 (adversary pass A1 sibling): an explicit post-order walk of the '+' nodes, not one PowerShell call per level: a '+' of 20000
    # parts ended the scan with CallDepthOverflow. A frame is (node, children done); the summaries are the ones the recursion made.
    $stack = [System.Collections.Generic.Stack[object]]::new()
    $stack.Push(@($Ast, $false))
    while ($stack.Count -gt 0) {
        $frame = $stack.Pop()
        $node = $frame[0]
        if ($script:literalTextMemo.ContainsKey($node)) { continue }
        $summary = $null
        $inner = Get-UnwrappedOperand $node
        if ($inner -is [System.Management.Automation.Language.BinaryExpressionAst] -and $inner.Operator -eq [System.Management.Automation.Language.TokenKind]::Plus) {
            if (-not $frame[1]) {
                $stack.Push(@($node, $true))
                $stack.Push(@($inner.Right, $false))
                $stack.Push(@($inner.Left, $false))
                continue
            }
            $left = $script:literalTextMemo[$inner.Left]
            $right = $script:literalTextMemo[$inner.Right]
            if ($null -ne $left -and $null -ne $right) { $summary = Join-LiteralTextSummary $left $right }
        }
        else {
            # r11 (sol r10 pass 12 A5): any other node is read by its constant value when it folds to one, else by its literal fragments in
            # source order (Get-LiteralFragmentSummary: the same text the old walk joined, '' for a number), summarized per node from its
            # children's summaries. The old walk of every node's whole subtree (and a literal-only test that walked it again) made n nested
            # -f formats cost n(n+3)/2 node reads; each node is now read once.
            $text = Get-ConstantString $node
            $summary = if ($null -ne $text) { New-LiteralTextSummary $text } else { Get-LiteralFragmentSummary $node }
        }
        $script:literalTextMemo[$node] = $summary
    }
    return $script:literalTextMemo[$Ast]
}

function New-LiteralTextSummary([string]$Text) {
    # The summary of one known text: whether it holds 'PSDefault' or 'ParameterValues', and its first and last 15 characters.
    $hit = $Text -match '(?i)PSDefault|ParameterValues'
    return @{ hit = $hit; match = $(if ($hit) { $Matches[0] } else { '' }); head = $Text.Substring(0, [Math]::Min(15, $Text.Length))
              tail = $Text.Substring([Math]::Max(0, $Text.Length - 15)) }
}

function Join-LiteralTextSummary($Left, $Right) {
    # The summary of the text of $Left followed by the text of $Right (a hit across the seam is found in the left tail and the right head).
    $seam = $Left.tail + $Right.head
    $hit = $Left.hit -or $Right.hit -or ($seam -match '(?i)PSDefault|ParameterValues')
    $match = if ($Left.hit) { $Left.match } elseif ($Right.hit) { $Right.match } elseif ($hit) { $Matches[0] } else { '' }
    $joinedHead = $Left.head + $Right.head
    $summary = @{ hit = $hit; match = $match; head = $joinedHead.Substring(0, [Math]::Min(15, $joinedHead.Length))
                  tail = $seam.Substring([Math]::Max(0, $seam.Length - 15)) }
    if ($Left.head.Length -ge 15) { $summary.head = $Left.head }
    if ($Right.tail.Length -ge 15) { $summary.tail = $Right.tail }
    return $summary
}

function Get-AstChildren($Ast) {
    # r11 (sol r10 pass 12 A5): the direct children of $Ast in source order, from an index of its whole tree built by ONE walk.
    $children = $null
    if ($script:astChildIndex.TryGetValue($Ast, [ref]$children)) { return , $children }
    $top = Get-TreeTop $Ast
    foreach ($n in @($top.FindAll({ param($x) $true }, $true))) {
        $script:scanCost.literalWork++
        if (-not $script:astChildIndex.ContainsKey($n)) { $script:astChildIndex[$n] = [System.Collections.Generic.List[object]]::new() }
        if ($null -eq $n.Parent -or [object]::ReferenceEquals($n, $top)) { continue }
        $list = $null
        if (-not $script:astChildIndex.TryGetValue($n.Parent, [ref]$list)) { $list = [System.Collections.Generic.List[object]]::new(); $script:astChildIndex[$n.Parent] = $list }
        $list.Add($n)
    }
    if (-not $script:astChildIndex.TryGetValue($Ast, [ref]$children)) { $children = [System.Collections.Generic.List[object]]::new(); $script:astChildIndex[$Ast] = $children }
    return , $children
}

function Get-LiteralFragmentSummary($Ast) {
    # r11 (sol r10 pass 12 A5): the summary (New-LiteralTextSummary) of the string constants under $Ast joined in source order, or $null
    # when $Ast holds a variable (other than $true, $false, $null), a command, a script block or a $using: (Test-BuiltFromLiteralsOnly).
    # Memoized per node and built from the children's summaries, so every node of a tree is summarized once.
    $memoized = $null
    if ($script:fragmentSummaryMemo.TryGetValue($Ast, [ref]$memoized)) { return $memoized }
    # r20 (adversary pass A1 sibling): an explicit post-order walk, not one PowerShell call per level of nesting (a '+' of 20000 parts, or
    # any expression nested that deep, ended the scan with CallDepthOverflow). A frame is (node, its children once expanded); a node is
    # summarized when all its children are, from their memoized summaries, in source order.
    $stack = [System.Collections.Generic.Stack[object]]::new()
    $stack.Push(@($Ast, $null))
    while ($stack.Count -gt 0) {
        $frame = $stack.Peek()
        $node = $frame[0]
        if ($script:fragmentSummaryMemo.ContainsKey($node)) { [void]$stack.Pop(); continue }
        $summary = $null
        $leaf = $true
        if ($node -is [System.Management.Automation.Language.VariableExpressionAst]) {
            if (@('true', 'false', 'null') -contains $node.VariablePath.UserPath.ToLowerInvariant()) { $summary = New-LiteralTextSummary '' }
        }
        elseif ($node -is [System.Management.Automation.Language.CommandAst] -or $node -is [System.Management.Automation.Language.ScriptBlockExpressionAst] -or
                $node -is [System.Management.Automation.Language.UsingExpressionAst]) { $summary = $null }
        elseif ($node -is [System.Management.Automation.Language.StringConstantExpressionAst]) { $summary = New-LiteralTextSummary ([string]$node.Value) }
        else { $leaf = $false }
        if (-not $leaf -and $null -eq $frame[1]) {
            # Get-AstChildren hands back its List whole (`return , $children`), so its elements are read from the List itself.
            $frame[1] = (Get-AstChildren $node).ToArray()
            for ($k = $frame[1].Count - 1; $k -ge 0; $k--) {
                if (-not $script:fragmentSummaryMemo.ContainsKey($frame[1][$k])) { $stack.Push(@($frame[1][$k], $null)) }
            }
            continue
        }
        [void]$stack.Pop()
        $script:scanCost.literalWork++
        if (-not $leaf) {
            $summary = New-LiteralTextSummary ''
            foreach ($child in $frame[1]) {
                $part = $script:fragmentSummaryMemo[$child]
                if ($null -eq $part) { $summary = $null; break }
                $summary = Join-LiteralTextSummary $summary $part
            }
        }
        $script:fragmentSummaryMemo[$node] = $summary
    }
    return $script:fragmentSummaryMemo[$Ast]
}

function Get-DefaultParameterValuesReference($Root) {
    # $null when nothing in $Root can read or change $PSDefaultParameterValues, otherwise @{ Ast; Reason }. A default it holds binds a
    # parameter the call does not name ('Get-AttrCudaEmbeddedFunctionSource:ModulePath', '*:ModulePath', 'Join-Path:AdditionalChildPath',
    # 'New-Item:Name'), so no command in the file binds the way its text reads (r9, sol r8). Any reference counts, not only an
    # assignment: the dictionary is changed in place ([...] =, .Add(), a member set) and can be reached through a second variable.
    foreach ($n in @($Root.FindAll({ param($x) $x -is [System.Management.Automation.Language.VariableExpressionAst] -or
                                               $x -is [System.Management.Automation.Language.StringConstantExpressionAst] -or
                                               $x -is [System.Management.Automation.Language.ExpandableStringExpressionAst] -or
                                               $x -is [System.Management.Automation.Language.BinaryExpressionAst] -or
                                               $x -is [System.Management.Automation.Language.MemberExpressionAst] }, $true))) {
        # r11 (Dot B11, r10 adversary A1): a name built from literals is read by the string it folds to ('PS'+'Default'+'Parameter'+'Values',
        # 'PSDef'+'aultPara'+'meterValues'), whether it is an operand or a member name.
        if ($n -is [System.Management.Automation.Language.BinaryExpressionAst]) {
            $folded = Get-ConstantString $n
            # r5 (pass 7 A1): a fold past the length limit has no value, but its text is still fixed by the source; a '+' built only from
            # literals is read by its joined literal fragments (in source order), so a 4103-character `'xx..x' + 'PS' + 'Default'` keeps
            # the base's refusal.
            if ($null -eq $folded) {
                $summary = Get-LiteralTextSummary $n
                if ($null -ne $summary -and $summary.hit) { return [pscustomobject]@{ Ast = $n; Reason = "a name built from literals, past the fold limit, whose text holds '$($summary.match)'" } }
                continue
            }
            if ($null -ne $folded -and $folded -match '(?i)PSDefault|ParameterValues') { return [pscustomobject]@{ Ast = $n; Reason = "a name built from literals that folds to '$(if ($folded.Length -gt 80) { $folded.Substring(0, 80) + '...' } else { $folded })'" } }
            continue
        }
        if ($n -is [System.Management.Automation.Language.MemberExpressionAst]) {
            if ((Get-MemberNameValue $n.Member) -ieq 'PSDefaultParameterValues') { return [pscustomobject]@{ Ast = $n; Reason = 'a member named PSDefaultParameterValues' } }
            continue
        }
        if ($n -is [System.Management.Automation.Language.VariableExpressionAst]) {
            $user = $n.VariablePath.UserPath
            if ($user -match '^(?i:variable):(.*)$') {
                if (Test-VariableTailReaches (Get-ProviderLeaf $Matches[1]) 'PSDefaultParameterValues') { return [pscustomobject]@{ Ast = $n; Reason = 'the variable: drive' } }
            }
            elseif ((Get-ProviderLeaf $user) -ieq 'PSDefaultParameterValues') { return [pscustomobject]@{ Ast = $n; Reason = 'a reference to $PSDefaultParameterValues' } }
        }
        # r9 adversary A3: a name built from fragments ('PSDefault' + 'ParameterValues') has no string node of its own, so a fragment counts.
        elseif (([string]$n.Value) -match '(?i)PSDefault|ParameterValues') { return [pscustomobject]@{ Ast = $n; Reason = 'a string that names, or is a fragment of, PSDefaultParameterValues' } }
    }
    $route = Get-VariableRouteBinding $Root 'PSDefaultParameterValues'
    if ($route) { return [pscustomobject]@{ Ast = $Root; Reason = $route } }
    return $null
}

function Test-Provable($Ast, $Root, $Visiting) {
    if ($null -eq $Ast) { return $false }
    # A redirection (`Join-Path $Work 'x' > $null`) discards the value, so the expression is not the path it names.
    if ($Ast -is [System.Management.Automation.Language.CommandExpressionAst]) {
        if ($Ast.Redirections.Count -gt 0) { return $false }
        return (Test-Provable $Ast.Expression $Root $Visiting)
    }
    if ($Ast -is [System.Management.Automation.Language.ParenExpressionAst]) { return (Test-Provable $Ast.Pipeline $Root $Visiting) }
    if ($Ast -is [System.Management.Automation.Language.PipelineAst]) {
        if ($Ast.PipelineElements.Count -ne 1) { return $false }
        return (Test-Provable $Ast.PipelineElements[0] $Root $Visiting)
    }
    if ($Ast -is [System.Management.Automation.Language.CommandAst]) {
        if ($Ast.GetCommandName() -cne 'Join-Path' -or $Ast.InvocationOperator -ne 'Unknown' -or $Ast.Redirections.Count -gt 0) { return $false }
        $elements = @($Ast.CommandElements | Select-Object -Skip 1)
        # Exactly `Join-Path <base> <child>` (positional), nothing else.
        if ($elements.Count -ne 2) { return $false }
        if (@($elements | Where-Object { $_ -is [System.Management.Automation.Language.CommandParameterAst] }).Count -gt 0) { return $false }
        if (-not (Test-SafeChild $elements[1])) { return $false }
        return (Test-Provable $elements[0] $Root $Visiting)
    }
    if ($Ast -is [System.Management.Automation.Language.VariableExpressionAst]) {
        if ($Ast.Splatted) { return $false }
        $v = Get-VariableName $Ast
        if ($v.scope -ne '') { return $false }
        if ($v.name -eq 'null') { return $true }
        # r9 adversary A3 (advisory, same class): a foreach variable, a multi-target assignment, [ref], a variable parameter or a variable
        # route replaces the value an assignment proved (`foreach ($dest in @('C:\outside'))`), for $Work as for any destination. A
        # parameter of a nested function binds only inside it, so it counts when it encloses THIS use (r9 adversary A4: `function Mutate
        # { param([string]$d) New-Item -Path $d }` writes wherever the caller says, whatever the outer `$d = Join-Path $Work 'ok'` holds).
        if (@(Get-OtherBindings $Root $v.name | Where-Object { $_ -ne 'unbound' }).Count -gt 0 -or (Get-VariableRoute $Root $v.name)) { return $false }
        # r13 (sol r12 pass 3 A7 sibling): through the memoized walk (Test-EnclosingParameter), not a full parent-chain walk per use.
        if (Test-EnclosingParameter $Ast $v.name) { return $false }
        if ($v.name -ceq 'Work') { return $true }   # R5 separately proves $Work's single canonical assignment
        if (-not $Visiting.Add($v.name.ToLowerInvariant())) { return $false }
        try {
            $assignments = @(Get-AssignmentsTo $Root $v.name)
            if ($assignments.Count -eq 0) { return $false }
            # A data section binds the variable to a value this proof cannot read.
            if (@(Get-DataStatementsBinding $Root $v.name).Count -gt 0) { return $false }
            foreach ($a in $assignments) {
                if ($a.Operator -ne [System.Management.Automation.Language.TokenKind]::Equals) { return $false }
                if ($a.Left -isnot [System.Management.Automation.Language.VariableExpressionAst]) { return $false }
                if ((Get-VariableName $a.Left).scope -ne '') { return $false }
                if (-not (Test-Provable $a.Right $Root $Visiting)) { return $false }
            }
            return $true
        } finally {
            [void]$Visiting.Remove($v.name.ToLowerInvariant())
        }
    }
    return $false
}

$script:knownCommandSet = $null
$script:knownCommandSetFor = $null

function Get-KnownCommandSet([string[]]$ModuleFunctions) {
    # The allowlisted cmdlets and $ModuleFunctions as one exact-case set, built once per LIST: the run's $moduleFunctions is a [string[]],
    # which reaches Invoke-Scan's [string[]] parameter as the same object, so every scan of the run shares one set; any other list gets its own.
    if ($null -ne $script:knownCommandSet -and $null -ne $ModuleFunctions -and [object]::ReferenceEquals($script:knownCommandSetFor, $ModuleFunctions)) { return , $script:knownCommandSet }
    $set = [System.Collections.Generic.HashSet[string]]::new([StringComparer]::InvariantCulture)
    foreach ($name in @($allowedCmdlets) + @($ModuleFunctions)) { $script:scanCost.moduleNameWork++; [void]$set.Add([string]$name) }
    $script:knownCommandSet = $set
    $script:knownCommandSetFor = $ModuleFunctions
    return , $set
}

function Invoke-Scan([string]$Source, [string]$Text, [string[]]$ModuleFunctions, [switch]$FunctionBody, [string]$FileName = '') {
    $tokens = $null; $errors = $null
    # ATTR3-SCAN-UNBOUNDED-SOUNDNESS-1 r1 pass 2 A9: a template is a .ps1 job, so it is parsed under a .ps1 name and S2 applies to it.
    $root = if ($FileName) { [System.Management.Automation.Language.Parser]::ParseInput($Text, $FileName, [ref]$tokens, [ref]$errors) }
            else { [System.Management.Automation.Language.Parser]::ParseInput($Text, [ref]$tokens, [ref]$errors) }
    foreach ($err in @($errors)) {
        $violations.Add([ordered]@{ source = $Source; line = $err.Extent.StartLineNumber; rule = 'parse'; text = $err.Message; reason = 'template does not parse' })
    }
    if (-not $FunctionBody) { $scanned.Add($Source) }
    # R8 directives: `using module/assembly/namespace` and `#requires` pull in code the lint never sees.
    foreach ($using in @($root.UsingStatements)) {
        Add-Violation $Source $using 'R8' 'using statements are not allowed in a job template'
    }
    if ($null -ne $root.ScriptRequirements) {
        Add-Violation $Source $root 'R8' '#requires is not allowed in a job template'
    }
    # r9 rule 1: a $PSDefaultParameterValues entry binds parameters a command does not name ('New-Item:Name' hands New-Item the -Name
    # R2 forbids), so with any reference to it the scan's reading of every command here is unproven.
    $defaults = Get-DefaultParameterValuesReference $root
    if ($null -ne $defaults) {
        Add-Violation $Source $defaults.Ast 'unproven-binding' "`$PSDefaultParameterValues is reachable here ($($defaults.Reason)); a default it holds binds parameters no command names, so this scan's reading of every command is unproven" '' 'unproven-binding'
    }
    foreach ($shadow in @(Get-ShadowingDefinitions $root @($allowedCmdlets + 'New-Object'))) {
        Add-Violation $Source $shadow.Ast 'R1' (Get-ShadowReason $shadow.Kind ', so the scan cannot trust its own evaluation of that command')
    }
    $templateFunctions = @($root.FindAll({ param($n) $n -is [System.Management.Automation.Language.FunctionDefinitionAst] }, $true) | ForEach-Object { $_.Name })
    # r10 (sol r9 pass 10 A6 sibling): the R1 name check reads two SETS (exact case, as -ccontains compares): the allowlist and the
    # module functions, built once per run, and this tree's own functions. It scanned one list of all three per command.
    $knownShared = Get-KnownCommandSet $ModuleFunctions
    $templateSet = [System.Collections.Generic.HashSet[string]]::new([StringComparer]::InvariantCulture)
    foreach ($templateFunction in $templateFunctions) { [void]$templateSet.Add([string]$templateFunction) }

    # R1 / R2 / R3
    foreach ($command in $root.FindAll({ param($n) $n -is [System.Management.Automation.Language.CommandAst] }, $true)) {
        foreach ($element in $command.CommandElements) {
            if ($element -is [System.Management.Automation.Language.VariableExpressionAst] -and $element.Splatted) {
                Add-Violation $Source $command 'R2' 'splatting hides parameter names'
            }
        }
        $first = $command.CommandElements[0]
        if ($command.InvocationOperator -eq 'Dot') { Add-Violation $Source $command 'R3' 'dot-sourcing is not allowed'; continue }
        if ($command.InvocationOperator -eq 'Ampersand') {
            $ok = $false
            if ($first -is [System.Management.Automation.Language.StringConstantExpressionAst]) {
                $ok = ([string]$first.Value) -match '\.exe$'
            } elseif ($first -is [System.Management.Automation.Language.ExpandableStringExpressionAst]) {
                $ok = ([string]$first.Value) -match '\.exe$'
            } elseif ($first -is [System.Management.Automation.Language.VariableExpressionAst]) {
                $v = Get-VariableName $first
                $ok = ($v.scope -eq '' -and $childExecutables -ccontains $v.name)
            } elseif ($first -is [System.Management.Automation.Language.MemberExpressionAst] -and -not $first.Static -and
                      $first.Expression -is [System.Management.Automation.Language.VariableExpressionAst]) {
                $v = Get-VariableName $first.Expression
                $ok = ($v.scope -eq '' -and $childExecutables -ccontains $v.name -and $first.Member.Extent.Text -ceq 'FullName')
            }
            if (-not $ok) { Add-Violation $Source $command 'R3' 'call operator on something other than an allowlisted child executable' }
            continue
        }
        $name = $command.GetCommandName()
        if ([string]::IsNullOrEmpty($name) -or $first -isnot [System.Management.Automation.Language.StringConstantExpressionAst] -or
            $first.StringConstantType -ne 'BareWord') {
            Add-Violation $Source $command 'R1' 'command name is not a bare literal'
            continue
        }
        $script:scanCost.moduleNameWork++
        if (-not ($knownShared.Contains($name) -or $templateSet.Contains($name))) {
            Add-Violation $Source $command 'R1' "'$name' is not an allowlisted cmdlet, template function or module function (exact case)"
            continue
        }
        $key = $name.ToLowerInvariant()
        if ($key -eq 'foreach-object') {
            # `ForEach-Object Delete` / `-MemberName Delete` invokes a method by NAME, invisible to R4.
            $arguments = @($command.CommandElements | Select-Object -Skip 1)
            $onlyBlocks = @($arguments | Where-Object {
                -not ($_ -is [System.Management.Automation.Language.ScriptBlockExpressionAst])
            }).Count -eq 0
            if (-not $onlyBlocks) {
                Add-Violation $Source $command 'R2' 'ForEach-Object may only take script blocks (no -MemberName, no member-name string)'
            }
        }
        if ($key -eq 'new-item') {
            if ((Get-NamedArguments $command @('Name') $name).Count -gt 0) {
                Add-Violation $Source $command 'R2' 'New-Item -Name is not allowed (it can traverse out of -Path)'
            }
            # Only a plain directory or file; a SymbolicLink/Junction/HardLink under $Work would let a
            # later provable write land outside it.
            $types = Get-NamedArguments $command @('ItemType') $name
            $typeOk = $types.Count -eq 1 -and $null -ne $types[0] -and
                ($types[0] -is [System.Management.Automation.Language.StringConstantExpressionAst]) -and
                (@('Directory', 'File') -ccontains [string]$types[0].Value)
            if (-not $typeOk) {
                Add-Violation $Source $command 'R2' "New-Item must name -ItemType 'Directory' or 'File' literally"
            }
        }
        if (@('Remove-AttrCudaTree', 'Remove-AttrCudaPartialFile', 'Remove-AttrCudaInputFileByContent', 'New-AttrCudaOwnedRoot') -ccontains $name) {
            $roots = Get-NamedArguments $command @('TrustedRoot')
            $rootOk = $roots.Count -eq 1 -and $null -ne $roots[0] -and (
                ($roots[0] -is [System.Management.Automation.Language.VariableExpressionAst] -and $roots[0].VariablePath.UserPath -ceq 'AgentRoot') -or
                ($roots[0] -is [System.Management.Automation.Language.StringConstantExpressionAst] -and [string]$roots[0].Value -ceq 'C:\mlvtmp'))
            if (-not $rootOk) {
                Add-Violation $Source $command 'R2' "$name -TrustedRoot must be `$AgentRoot or 'C:\mlvtmp'"
            }
        }
        if ($mutatorParams.ContainsKey($key)) {
            $destinations = Get-NamedArguments $command $mutatorParams[$key] $name
            if ($key -ne 'start-process') {
                if ((Get-PositionalCount $command) -gt 0) {
                    Add-Violation $Source $command 'R2' "$name has a positional argument; its destination must be named"
                }
                if ($destinations.Count -eq 0) {
                    Add-Violation $Source $command 'R2' "$name has no named destination"
                }
            }
            foreach ($destination in $destinations) {
                $visiting = [System.Collections.Generic.HashSet[string]]::new()
                if (-not (Test-Provable $destination $root $visiting)) {
                    Add-Violation $Source $command 'R2' "$name destination is not provably under `$Work"
                }
            }
        }
    }

    # R4 .NET members
    foreach ($member in $root.FindAll({ param($n) $n -is [System.Management.Automation.Language.MemberExpressionAst] }, $true)) {
        $memberName = $member.Member.Extent.Text
        if ($member.Static) {
            $typeText = if ($member.Expression -is [System.Management.Automation.Language.TypeExpressionAst]) {
                $member.Expression.TypeName.FullName
            } else {
                '<non-type-expression>'
            }
            if ($allowedStatic -cnotcontains "${typeText}::$memberName") {
                Add-Violation $Source $member 'R4' "static member [$typeText]::$memberName is not allowlisted"
            }
        } elseif ($member -is [System.Management.Automation.Language.InvokeMemberExpressionAst]) {
            if ($member.Member -isnot [System.Management.Automation.Language.StringConstantExpressionAst] -or $allowedInstance -cnotcontains $memberName) {
                Add-Violation $Source $member 'R4' "instance method .$memberName() is not allowlisted"
            }
        }
    }

    # R5 assignments
    $workAssignments = @(Get-AssignmentsTo $root 'Work')
    foreach ($data in @(Get-DataStatementsBinding $root 'Work')) {
        Add-Violation $Source $data 'R5' '$Work is bound by a data statement, not assigned once in a canonical shape'
    }
    if ($FunctionBody) {
        # A function body is not a job: the "$Work assigned exactly once, at top level" proof belongs to the template.
    } elseif ($workAssignments.Count -ne 1) {
        $anchor = if ($workAssignments.Count -gt 1) { $workAssignments[1] } else { $root }
        Add-Violation $Source $anchor 'R5' "`$Work must be assigned exactly once (found $($workAssignments.Count))"
    } else {
        $a = $workAssignments[0]
        $rhs = ($a.Right.Extent.Text -replace '\s+', ' ').Trim()
        if ($a.Operator -ne [System.Management.Automation.Language.TokenKind]::Equals -or
            $a.Left -isnot [System.Management.Automation.Language.VariableExpressionAst] -or
            (Get-VariableName $a.Left).scope -ne '' -or
            (Get-VariableName $a.Left).name -cne 'Work' -or
            $canonicalWork -cnotcontains $rhs -or
            $a.Parent.Parent -ne $root) {
            Add-Violation $Source $a 'R5' '$Work is not assigned once, at top level, in a canonical shape'
        }
    }
    foreach ($a in $root.FindAll({ param($n) $n -is [System.Management.Automation.Language.AssignmentStatementAst] }, $true)) {
        $left = Get-AssignmentTarget $a.Left
        if ($left -is [System.Management.Automation.Language.IndexExpressionAst]) {
            if ($left.Target -isnot [System.Management.Automation.Language.VariableExpressionAst] -or (Get-VariableName $left.Target).scope -ne '' -or
                $rootVariables -contains (Get-VariableName $left.Target).name) {
                Add-Violation $Source $a 'R5' 'index assignment target must be a plain unscoped non-root variable'
            }
            continue
        }
        if ($left -isnot [System.Management.Automation.Language.VariableExpressionAst]) {
            $origin = if ($left -is [System.Management.Automation.Language.MemberExpressionAst]) { Get-ReceiverOrigin $left $root } else { '' }
            Add-Violation $Source $a 'R5' "assignment to $($left.GetType().Name) is not allowed" $origin
            if ($left -is [System.Management.Automation.Language.MemberExpressionAst] -and $script:receiverRouteReason) {
                Add-Violation $Source $a 'unproven-binding' "the receiver may be bound by $($script:receiverRouteReason), a route this scan cannot follow, so the object this property set reaches is unproven" '' 'unproven-binding'
            }
            continue
        }
        $v = Get-VariableName $left
        if ($v.scope -eq '') {
            if ($rootVariables -contains $v.name -and $a.Operator -ne [System.Management.Automation.Language.TokenKind]::Equals) {
                Add-Violation $Source $a 'R5' "compound assignment to root variable `$$($v.name)"
            }
            continue
        }
        if ($v.scope -ieq 'script' -and $rootVariables -notcontains $v.name) { continue }
        # UM-DLLPAIR-VCVARS-PATH-OVERFLOW-1: the DLL-pair job sets its own process PATH (the build children inherit it) to the module's minimal
        # build PATH, and clears the compiler variables vcvars64 appends to. Neither is a write: PATH is allowed ONLY as a plain '=' of exactly one
        # call to Get-AttrCudaMinimalBuildPath, and INCLUDE / LIB / LIBPATH ONLY as a plain '=' of $null; any other right-hand side stays R5.
        if ($v.scope -ieq 'env' -and $buildEnvCleared -contains $v.name) {
            if ($a.Operator -ne [System.Management.Automation.Language.TokenKind]::Equals -or $a.Right.Extent.Text -cne '$null') {
                Add-Violation $Source $a 'R5' "`$env:$($v.name) may only be cleared (= `$null)"
            }
            continue
        }
        if ($v.scope -ieq 'env' -and $v.name -ieq 'PATH') {
            $rhs = $a.Right
            $call = $null
            if ($rhs -is [System.Management.Automation.Language.PipelineAst] -and $rhs.PipelineElements.Count -eq 1 -and
                $rhs.PipelineElements[0] -is [System.Management.Automation.Language.CommandAst]) { $call = $rhs.PipelineElements[0] }
            if ($a.Operator -ne [System.Management.Automation.Language.TokenKind]::Equals -or $null -eq $call -or
                $call.InvocationOperator -ne [System.Management.Automation.Language.TokenKind]::Unknown -or $call.GetCommandName() -cne 'Get-AttrCudaMinimalBuildPath') {
                Add-Violation $Source $a 'R5' "`$env:PATH may only be assigned (=) one call to Get-AttrCudaMinimalBuildPath"
            }
            continue
        }
        if ($v.scope -ieq 'env' -and $allowedEnv -contains $v.name) {
            $visiting = [System.Collections.Generic.HashSet[string]]::new()
            if ($a.Operator -ne [System.Management.Automation.Language.TokenKind]::Equals -or -not (Test-Provable $a.Right $root $visiting)) {
                Add-Violation $Source $a 'R5' "`$env:$($v.name) must be assigned a provable path under `$Work"
            }
            continue
        }
        Add-Violation $Source $a 'R5' "scoped assignment `$$($v.scope):$($v.name) is not allowed"
    }

    # R6 redirections
    foreach ($redirect in $root.FindAll({ param($n) $n -is [System.Management.Automation.Language.FileRedirectionAst] }, $true)) {
        $visiting = [System.Collections.Generic.HashSet[string]]::new()
        if (-not (Test-Provable $redirect.Location $root $visiting)) {
            Add-Violation $Source $redirect 'R6' 'redirection target is not $null or provably under $Work'
        }
    }
}

# r12 (sol r11 pass 13 A8 sibling): built below, once the modules are read, from their PHYSICAL paths, so the function names come from the
# same file the module's text and identity do, not from a second read through a link on the spelled path.
$moduleFunctions = [string[]]@()

$repoRoot = (Resolve-Path -LiteralPath (Join-Path $PSScriptRoot '..\..')).Path.TrimEnd('\') + '\'

function Get-RepoRelativePath([string]$Path) {
    # r13 (sol r12 pass 3 A6 sibling): the label of a '\\?\' or '\\.\' spelling is the label of its Win32 spelling.
    $full = (Resolve-Path -LiteralPath $Path).ProviderPath
    $win32 = ConvertFrom-DevicePathSpelling $full
    if ($null -ne $win32) { $full = $win32 }
    if ($full.StartsWith($repoRoot, [StringComparison]::OrdinalIgnoreCase)) { $full = $full.Substring($repoRoot.Length) }
    return ($full -replace '\\', '/')
}

# The -ModulePath modules, parsed and their top-level aliases read BEFORE any template is scanned (ATTR3-SCAN-UNBOUNDED-SOUNDNESS-1 r1
# adversary A4): a template's command names are read through the modules' Import-Module -Prefix values (E5), and S4 reads the modules'
# AttrCudaModulePath bindings, so neither may depend on whether -SpliceSource was given.
# r8 (sol r7 P9-A7): the maps are keyed ORDINALLY. `[ordered]@{}` and `@{}` compare keys ignoring case, so on a case-sensitive directory
# A.psm1 and a.psm1 were one entry and the later file's bytes answered for both; two files are two modules unless they are one path.
function New-ModuleMap { return , [System.Collections.Specialized.OrderedDictionary]::new([StringComparer]::Ordinal) }

function Select-ModuleKeysByFullPath($Keys, $FullPaths, [string]$Path) {
    # The module key(s) whose file IS $Path. r10 (sol r9 pass 10 A1, A8): both sides are on-disk spellings (Get-PhysicalPath), so they
    # compare ordinally: the old case-folded fallback bound a call naming a.psm1, which does not exist in a case-sensitive directory, to
    # A.psm1 there (A8), and two spellings of one file on a case-insensitive directory were two modules (A1).
    # r15 (sol r15 pass 2 A6): answered from an index of $FullPaths by path (built once per map and size) and a set of $Keys (once per
    # key collection), so n call sites against n modules cost n lookups, not n x n comparisons (moduleNameWork counts the index work).
    # The caches are made on first use (a probe that loads this function alone has none).
    if ($null -eq (Get-Variable -Name modulePathIndex -Scope Script -ValueOnly -ErrorAction SilentlyContinue)) {
        $script:modulePathIndex = [System.Collections.Generic.Dictionary[object, object]]::new([System.Collections.Generic.ReferenceEqualityComparer]::Instance)
        $script:moduleKeySets = [System.Collections.Generic.Dictionary[object, object]]::new([System.Collections.Generic.ReferenceEqualityComparer]::Instance)
    }
    $work = 0L
    $entry = $null
    # r15 (sol r15 pass 3 A1): the map is read through PSBase (a module labelled 'Keys' or 'Count' is a KEY, which PowerShell's member lookup
    # on a dictionary answers before the property), as every module-map read is (r12 pass 1 A2).
    if (-not $script:modulePathIndex.TryGetValue($FullPaths, [ref]$entry) -or $entry.count -ne $FullPaths.PSBase.Count) {
        $index = [System.Collections.Generic.Dictionary[string, object]]::new([StringComparer]::Ordinal)
        foreach ($k in @($FullPaths.PSBase.Keys)) {
            $work++
            $p = [string]$FullPaths[$k]
            if (-not $index.ContainsKey($p)) { $index[$p] = [System.Collections.Generic.List[string]]::new() }
            $index[$p].Add([string]$k)
        }
        $entry = @{ count = $FullPaths.PSBase.Count; index = $index }
        $script:modulePathIndex[$FullPaths] = $entry
    }
    $keySet = $null
    if (-not $script:moduleKeySets.TryGetValue($Keys, [ref]$keySet)) {
        $keySet = [System.Collections.Generic.HashSet[string]]::new([StringComparer]::Ordinal)
        foreach ($k in @($Keys)) { $work++; [void]$keySet.Add([string]$k) }
        $script:moduleKeySets[$Keys] = $keySet
    }
    $work++
    if ($null -ne (Get-Variable -Name scanCost -Scope Script -ValueOnly -ErrorAction SilentlyContinue)) { $script:scanCost.moduleNameWork += $work }
    $hits = $null
    if (-not $entry.index.TryGetValue($Path, [ref]$hits)) { return @() }
    return @($hits | Where-Object { $keySet.Contains($_) })
}

function Get-ModuleDefinitionIndex([string]$Text) {
    # r16 (sol r15 pass 3 A2 = pass 4 A2): every function a module's text defines for the extractor, found in ONE pass over the text, so n
    # distinct names looked up in one module cost the text once, not the whole text (and the line breaks before each body) per name.
    # The extractor's pattern for a name N is `(?ms)^function\s+N\s*\{.*?^\}`. For a PLAIN name (non-empty, no whitespace, no '{'), N
    # matches a header exactly when the header's name run (the longest run of characters that are neither whitespace nor '{' after the
    # whitespace that follows 'function') IS N: the run is followed only by whitespace and '{', and N cannot end inside it. So the headers
    # are filed under their run here. The body ends at the first '}' that starts a line after the header's '{' (the lazy `.*?^\}`); the
    # leftmost header of a name is the one the extractor reads, and when it has no such line, no later header has one either.
    # Answers a Dictionary (ordinal, as the pattern compares) of run -> @{ index; end; line }: end = -1 when no line closes it.
    $index = [System.Collections.Generic.Dictionary[string, object]]::new([StringComparer]::Ordinal)
    if ($null -ne (Get-Variable -Name scanCost -Scope Script -ValueOnly -ErrorAction SilentlyContinue)) { $script:scanCost.spliceLookupWork += $Text.Length + 1 }
    $closings = [regex]::Matches($Text, "`n\}")
    $nextClosing = 0
    $line = 1
    $at = 0
    foreach ($header in [regex]::Matches($Text, '(?m)^function\s+([^\s{]+)\s*\{')) {
        # Line breaks between the previous header and this one, each read once (the line of every header in one pass).
        while ($at -lt $header.Index) {
            # A [char] search (ordinal): a string search is culture-aware and does not find the "`n" of a "`r`n" pair.
            $newline = $Text.IndexOf([char]10, $at, $header.Index - $at)
            if ($newline -lt 0) { break }
            $line++
            $at = $newline + 1
        }
        $at = $header.Index
        $brace = $header.Index + $header.Length - 1
        # The closings are in text order and so are the headers' braces: one pointer walks both (each closing passed once in all).
        while ($nextClosing -lt $closings.Count -and $closings[$nextClosing].Index -le $brace) { $nextClosing++ }
        $name = $header.Groups[1].Value
        if ($index.ContainsKey($name)) { continue }
        $end = if ($nextClosing -lt $closings.Count) { $closings[$nextClosing].Index + 2 } else { -1 }
        $index[$name] = @{ index = $header.Index; end = $end; line = $line }
    }
    return , $index
}

function Find-ModuleDefinition($Index, [string]$Text, [string]$Name) {
    # r16: the extractor's answer for $Name in a module whose Get-ModuleDefinitionIndex is $Index: @{ found; body; line }, found = $false
    # when the module defines no extractable function of that name. $null when $Name is not a plain name (empty, or with whitespace or
    # '{' in it): the extractor's pattern can then match a header whose run differs from the name, which the index does not file, so the
    # caller refuses the call (fail closed) instead of searching the text per name.
    if (-not [regex]::IsMatch($Name, '\A[^\s{]+\z')) { return $null }
    $definition = $null
    if (-not $Index.TryGetValue($Name, [ref]$definition) -or $definition.end -lt 0) { return @{ found = $false; body = $null; line = 0 } }
    return @{ found = $true; body = $Text.Substring($definition.index, $definition.end - $definition.index); line = $definition.line }
}

function ConvertFrom-DevicePathSpelling([string]$Full) {
    # r13 (sol r12 pass 3 A6): the Win32 spelling of a device path ('\\?\C:\x', '\\.\C:\x', '\\?\UNC\server\share\x'), $Full itself when
    # it is not one, or $null when it names no drive or share path. Under '\\?\' nothing is normalized, so a '.' or '..' step, a
    # component ending with a dot or a space, or a '/' is a different name from its Win32 spelling: such a path has no identity.
    if ($Full -notmatch '^[\\/]{2}[?.][\\/]') { return $Full }
    $rest = $Full.Substring(4)
    if ($Full[2] -eq '?') {
        if ($rest.Contains('/')) { return $null }
        if (@($rest.Split('\') | Where-Object { $_ -eq '.' -or $_ -eq '..' -or $_ -match '[. ]$' }).Count -gt 0) { return $null }
    }
    if ($rest -cmatch '^[A-Za-z]:(\\|$)') { return $rest }
    if ($rest -match '^(?i:UNC)[\\/](.+)$') { return '\\' + $Matches[1] }
    return $null
}

function ConvertFrom-LoopbackAdminShare([string]$Full) {
    # r14 (sol r13 pass 2 A5): the drive spelling of a path on THIS host's administrative share of a drive ('\\localhost\C$\x',
    # '\\127.0.0.1\c$\x' are 'C:\x': the share X$ is the root of drive X), or $Full itself otherwise.
    # Any other server (another host, an address or name the scan does not know as this host) keeps its UNC spelling: two spellings of
    # one file the scan cannot prove one stay two modules (refused, never merged).
    if ($Full -notmatch '^\\\\([^\\]+)\\([A-Za-z])\$(\\.*)?$') { return $Full }
    $server = $Matches[1]; $drive = $Matches[2].ToUpperInvariant(); $rest = $Matches[3]
    # r14 (sol r14 pass 3 A4): never $env:COMPUTERNAME: an environment variable a caller can set to a peer's name, whose C$ share is the
    # PEER's drive. Only the loopback names map.
    $loopback = @('localhost', '127.0.0.1')
    if (@($loopback | Where-Object { [string]::Equals($_, $server, [StringComparison]::OrdinalIgnoreCase) }).Count -eq 0) { return $Full }
    return ($drive + ':' + $(if ([string]::IsNullOrEmpty($rest)) { '\' } else { $rest }))
}

function Read-AllStreamBytes($Stream) {
    # Every byte of $Stream from its current position, as one array.
    $buffer = [IO.MemoryStream]::new()
    $Stream.CopyTo($buffer)
    # r19 pass 2 A3: every byte read from an input is charged (inputReadWork), so repeated reads of one file show in the scaling pins.
    if ($null -ne $script:scanCost -and $script:scanCost.Contains('inputReadWork')) { $script:scanCost.inputReadWork += $buffer.Length }
    return , $buffer.ToArray()
}

function Get-PhysicalPath([string]$Path, [int]$Hops = 0, $Hold = $null) {
    # r13 (sol r12 pass 3 A5; r13 pass 1 A3): $Hold, a [ref] when given, receives the file the path resolves to, OPENED at its resolution
    # (read access, no write or delete sharing), so it cannot be replaced or rewritten while the caller holds it. A file creation and
    # last-write times and length cannot tell two records apart (one stamp, two texts); holding the file from its resolution can.
    # r10 (sol r9 pass 10 A1, A8): the full path of the FILE $Path opens, spelled as the file system stores each component, or $null when
    # no file answers to it. A component spelled exactly as a directory entry is that entry (on any file system); otherwise the file system
    # opened it ignoring case, and a directory where it opens can hold only one entry equal to it ignoring case, so that entry is the one.
    # A component the enumeration cannot match (an 8.3 short name) is kept as given: two spellings through it stay two modules (refused as
    # ambiguous, never merged).
    try { $full = [IO.Path]::GetFullPath($Path) } catch { return $null }
    # r13 (sol r12 pass 3 A6): '\\?\C:\x' and '\\.\C:\x' are C:\x, so one file has one identity whatever device spelling names it.
    $win32 = ConvertFrom-DevicePathSpelling $full
    if ($null -eq $win32) { return $null }
    if ($win32 -cne $full) { try { $full = [IO.Path]::GetFullPath($win32) } catch { return $null } }
    # r14 (sol r13 pass 2 A5): '\\localhost\C$\x' (this host's administrative share of drive C) is C:\x, so the two spellings are one file.
    # r14 (sol r14 pass 1 A3): only when the share spelling itself opens: the extractor opens the path as spelled, so a share this host
    # does not offer (or this account cannot read) binds nothing, even though the drive path behind it exists.
    $local = ConvertFrom-LoopbackAdminShare $full
    if ($local -cne $full) {
        if (-not [IO.File]::Exists($full)) { return $null }
        try { $full = [IO.Path]::GetFullPath($local) } catch { return $null }
    }
    if (-not [IO.File]::Exists($full)) { return $null }
    $root = [IO.Path]::GetPathRoot($full)
    if ($root -cmatch '^[A-Za-z]:\\$') { $root = $root.ToUpperInvariant() }
    # r13 pass 1 A2: a UNC root's server and share names ignore case (\\scanbox\Fixtures is \\SCANBOX\FIXTURES), and no enumeration
    # below the root respells them, so the root is upper-cased as a drive letter is; names below it keep their on-disk spelling.
    elseif ($root -match '^\\\\[^\\]+\\[^\\]+\\?$') { $root = $root.ToUpperInvariant() }
    $current = $root
    $options = [IO.EnumerationOptions]::new()
    $options.MatchCasing = [IO.MatchCasing]::CaseInsensitive
    $options.MatchType = [IO.MatchType]::Simple
    $options.AttributesToSkip = [IO.FileAttributes]::None
    $options.IgnoreInaccessible = $true
    $components = @($full.Substring([IO.Path]::GetPathRoot($full).Length).Split([IO.Path]::DirectorySeparatorChar, [StringSplitOptions]::RemoveEmptyEntries))
    for ($index = 0; $index -lt $components.Count; $index++) {
        $component = $components[$index]
        $entries = @()
        try { $entries = @([IO.Directory]::GetFileSystemEntries($current, $component, $options) | ForEach-Object { [IO.Path]::GetFileName($_) }) } catch { $entries = @() }
        $exact = @($entries | Where-Object { [string]::Equals($_, $component, [StringComparison]::Ordinal) })
        $folded = @($entries | Where-Object { [string]::Equals($_, $component, [StringComparison]::OrdinalIgnoreCase) })
        $spelled = if ($exact.Count -ge 1) { $component } elseif ($folded.Count -eq 1) { [string]$folded[0] } else { $component }
        $current = [IO.Path]::Combine($current, $spelled)
        # r10 (sol r10 pass 11 A4): a component that is a link (a junction or a symbolic link) is the file or directory it resolves to,
        # so C:\case\Link\Extractor.psm1 through a junction to C:\case\Real is the module C:\case\Real\Extractor.psm1. A link that does
        # not resolve, or more than 32 of them, binds nothing (fail closed). A hard link is a second NAME of one file, which this
        # spelling-based identity cannot see: two hard-linked names stay two modules (refused as ambiguous, never merged).
        # r13 pass 2 A4: the last component is OPENED before it is classified, so no record can be swapped in between the check that it is
        # a plain file and the open (a swap before the open is the record the handle holds, and the caller's second resolution compares it).
        $opened = $null
        if ($index -eq $components.Count - 1 -and $Hold -is [ref]) {
            # r21 (adversary pass 2 A1): the open's error is kept ($script:holdOpenError), so a caller can tell a file that exists but
            # cannot be opened (another handle denies read sharing, or holds write access) from a path with no identity.
            try { $opened = [IO.FileStream]::new($current, [IO.FileMode]::Open, [IO.FileAccess]::Read, [IO.FileShare]::Read) } catch { $script:holdOpenError = $_.Exception; return $null }
        }
        $item = $null
        try { $item = Get-Item -LiteralPath $current -Force -ErrorAction Stop } catch { if ($null -ne $opened) { $opened.Dispose() }; return $null }
        if ($null -ne $item.LinkTarget -and $null -ne $opened) { $opened.Dispose(); $opened = $null }
        if ($null -ne $item.LinkTarget) {
            if ($Hops -ge 32) { return $null }
            # r12 (sol r11 pass 13 A9): ONE link per hop (its immediate target), so a chain of 33 links is 33 hops and binds nothing; the
            # final target of the whole chain, charged as one hop, let any chain the file system can open through.
            # r12 pass 2 A8: a link target with a '..' step (hop\..\Probe.psm1) is resolved lexically on one file system and after
            # following hop on another, so the file it opens cannot be named: no identity (fail closed).
            if (@(([string]$item.LinkTarget) -split '[\\/]') -contains '..') { return $null }
            $target = $null
            try { $target = $item.ResolveLinkTarget($false) } catch { $target = $null }
            if ($null -eq $target) { return $null }
            $rest = @($components | Select-Object -Skip ($index + 1))
            return (Get-PhysicalPath ([IO.Path]::Combine([string[]](@($target.FullName) + $rest))) ($Hops + 1) $Hold)
        }
        if ($null -ne $opened) {
            if ($item -isnot [IO.FileInfo]) { $opened.Dispose(); return $null }
            $Hold.Value = $opened
        }
    }
    return $current
}

function Read-ModuleFile([string]$Path, [switch]$Keep) {
    # r19 pass 2 A1: -Keep hands the caller the handle the bytes were read from (held: read sharing only) instead of closing it, so the
    # module stays held with no gap between its read and the scan's hold (Register-HeldInput); the result's .held is that handle.
    # A -ModulePath module: @{ physical = the file its identity names (Get-PhysicalPath); text = its bytes }.
    # r12 (sol r11 pass 13 A8): the bytes are read through the PHYSICAL path (every link already resolved), never through the spelling
    # again: a junction on the spelled path retargeted between the two reads would hand one file's identity another file's body.
    # r12 (sol r12 pass 1 A1): a path no file answers to through at most 32 links has NO identity, and is never read through its spelling
    # instead: physical and text are both $null, and the caller reports the module as unreadable (fail closed).
    # r13 (sol r12 pass 3 A6): the file-system path (ProviderPath), never the provider-qualified one that a '\\?\' spelling makes of .Path.
    $full = (Resolve-Path -LiteralPath $Path).ProviderPath
    # r16 (sol r15 pass 3 A3 = pass 4 A3): bytesSha256 is a SHA-256 of the BYTES read (hex), the identity a second read of the same module
    # is compared by: the decoder strips a byte order mark, so two different byte sequences can decode to one text.
    $none = [pscustomobject]@{ physical = $null; text = $null; bytesSha256 = $null }
    # r13 (sol r12 pass 3 A5; r13 pass 1 A3): the file is held from its resolution (Get-PhysicalPath -Hold: no write or delete sharing),
    # so it cannot be replaced or rewritten before or during the read, and its bytes are read from that handle. The spelled path is then
    # resolved AGAIN while it is held, and must reach the same physical path and the same bytes; otherwise the module changed between
    # resolution and read, and it has no identity (the caller ends the run nonzero).
    $held = $null
    try {
        $physical = Get-PhysicalPath $full 0 ([ref]$held)
        if ($null -eq $physical -or $held -isnot [IO.FileStream]) { return $none }
        $first = Read-AllStreamBytes $held
        $again = $null
        try {
            if ((Get-PhysicalPath $full 0 ([ref]$again)) -cne $physical -or $again -isnot [IO.FileStream]) { return $none }
            $second = Read-AllStreamBytes $again
        } finally { if ($again -is [IDisposable]) { $again.Dispose() } }
        if (-not [System.Linq.Enumerable]::SequenceEqual([byte[]]$first, [byte[]]$second)) { return $none }
        $text = [IO.StreamReader]::new([IO.MemoryStream]::new([byte[]]$first), [Text.UTF8Encoding]::new($false), $true).ReadToEnd()
        $bytesSha256 = [Convert]::ToHexString([Security.Cryptography.SHA256]::HashData([byte[]]$first))
        if ($Keep) {
            $kept = $held
            $held = $null
            return [pscustomobject]@{ physical = $physical; text = $text; bytesSha256 = $bytesSha256; held = $kept; bytes = [byte[]]$first }
        }
        return [pscustomobject]@{ physical = $physical; text = $text; bytesSha256 = $bytesSha256 }
    } catch { return $none }
    finally { if ($held -is [IDisposable]) { $held.Dispose() } }
}

$moduleTexts = New-ModuleMap
$moduleFullPaths = New-ModuleMap
$moduleAsts = New-ModuleMap
$moduleParseErrors = [System.Collections.Generic.List[object]]::new()
$modulePhysicalPaths = [System.Collections.Generic.Dictionary[string, string]]::new([StringComparer]::Ordinal)

function Test-ModuleReadSeen($Seen, [string]$Physical, [string]$Text, [string]$Spelling) {
    # r15 (sol r15 pass 1 A4): $true when the physical module was already read with these same bytes (a second spelling of it, or the same
    # path named twice: it is that module again), $false when it is new (recorded). A second read whose bytes DIFFER means the file changed
    # between the two reads, so the body the scan captured first may not be the one the extractor reads: the module has no identity and
    # the run ends nonzero (throw), as a module that changes between resolution and read does. The old rule kept the first bytes silently.
    # r16 (sol r15 pass 3 A3 = pass 4 A3): $Text is the read's bytesSha256 (Read-ModuleFile), never its decoded text: a byte order mark
    # added between the two reads decodes to the same text, but the extractor then reads other bytes.
    $first = $null
    if (-not $Seen.TryGetValue($Physical, [ref]$first)) { $Seen[$Physical] = $Text; return $false }
    if (-not [string]::Equals($first, $Text, [StringComparison]::Ordinal)) {
        throw "the -ModulePath '$Spelling' names the module '$Physical' again, and its bytes changed between the two reads, so the scan cannot read the module it names"
    }
    return $true
}

function Assert-ModuleBytesUnchanged($Seen) {
    # r19 (sol r17 pass 2 A2): the splice bodies, their hashes and every module verdict come from the bytes each module was read with at
    # the START of the scan, and a module replaced at the same path while the templates or bodies are scanned was reported and spliced
    # with its first body. After the last phase every module the scan read ($Seen: physical path -> bytesSha256, Test-ModuleReadSeen)
    # is read again through Read-ModuleFile, held as the first read was, and must still be the same file with the same bytes; otherwise
    # the run ends nonzero with no verdict (throw), as a module that changes between resolution and read does. A change after the scan
    # ends is outside any static scan (EXPLICIT LIMITS).
    foreach ($physical in @($Seen.PSBase.Keys)) {
        $again = Read-ModuleFile $physical
        if ($null -eq $again.physical -or $again.physical -cne $physical -or -not [string]::Equals([string]$again.bytesSha256, [string]$Seen[$physical], [StringComparison]::Ordinal)) {
            throw "the module '$physical' changed while the scan ran (its bytes at the end of the scan are not the bytes it was read with), so the scan cannot describe the module the extractor reads"
        }
    }
}

function Assert-ScanInputsUnchanged {
    # r19 (sol r17 pass 2 A2 siblings): the other inputs the verdict describes. A generator, template or splice source is hashed when the
    # scan reads it (Register-ScannedInput, before the read, so a change between the hash and the read differs here too), and a call's
    # spelled -ModulePath is bound to the file it opened mid-scan (Register-CallPathBinding): a link on that spelling retargeted later
    # makes the extractor read a file the scan did not bind. Both are checked again here.
    foreach ($inputPath in @($script:scannedInputHashes.PSBase.Keys)) {
        $now = Get-ScannedInputHash $inputPath
        if (-not [string]::Equals([string]$now, [string]$script:scannedInputHashes[$inputPath], [StringComparison]::Ordinal)) {
            throw "the input '$inputPath' changed while the scan ran (its bytes at the end of the scan are not the bytes it was read with), so the verdict does not describe it"
        }
    }
    foreach ($spelling in @($script:callPathBindings.PSBase.Keys)) {
        $now = [string](Get-PhysicalPath $spelling)
        if (-not [string]::Equals($now, [string]$script:callPathBindings[$spelling], [StringComparison]::Ordinal)) {
            throw "the -ModulePath '$spelling' a splice call names opened '$($script:callPathBindings[$spelling])' when the scan bound it and opens '$now' at the end of the scan, so the call's module is not the one the scan read"
        }
    }
}

$script:scannedInputHashes = [System.Collections.Generic.Dictionary[string, string]]::new([StringComparer]::Ordinal)
$script:heldInputs = [System.Collections.Generic.List[object]]::new()
$script:holdOpenError = $null
$script:scannedInputBytes = [System.Collections.Generic.Dictionary[string, object]]::new([StringComparer]::Ordinal)
$seenModuleSpellings = [System.Collections.Generic.HashSet[string]]::new([StringComparer]::Ordinal)
$script:callPathBindings =[System.Collections.Generic.Dictionary[string, string]]::new([StringComparer]::Ordinal)

function Get-ScannedInputHash([string]$Path) {
    # A SHA-256 (hex) of the file's bytes, or '' when it cannot be read (gone, locked): '' never equals a hash, so the check fails closed.
    try {
        $bytes = [IO.File]::ReadAllBytes($Path)
        if ($null -ne $script:scanCost -and $script:scanCost.Contains('inputReadWork')) { $script:scanCost.inputReadWork += $bytes.Length }
        return [Convert]::ToHexString([Security.Cryptography.SHA256]::HashData([byte[]]$bytes))
    } catch { return '' }
}

function Register-ScannedInput([string]$Path) {
    # r19 (sol r17 pass 2 A2 sibling): records the bytes of a generator, template, splice source or module as the scan reads it (the first
    # read of a path; a later read of the same path must find the same bytes, or the run ends nonzero). Returns the full path to read.
    # r19 pass 1 A1: a check at the end alone cannot see an edit saved after it, or one undone before it. The first read OPENS the file
    # with read sharing only and HOLDS it until the verdict is written (Close-ScannedInputs): no writer, delete or replace-by-rename can
    # change it in between, and the hash is taken from that handle. Every later read of it (ReadAllText, ParseFile) shares read access.
    # r19 pass 2 A1: the hold is on the FILE the spelling opens (Get-PhysicalPath -Hold), the spelling is bound to it
    # (Register-CallPathBinding, re-resolved at the end), and the bytes read from that handle are kept: every later read of the input
    # (Get-ScannedInputText) decodes THOSE bytes, never the spelling again, so a link retargeted and restored mid-scan cannot feed the scan
    # other bytes. Returns the physical path (the key of the held bytes).
    $full = (Resolve-Path -LiteralPath $Path).ProviderPath
    $bound = $null
    if ($script:callPathBindings.TryGetValue($full, [ref]$bound) -and $script:scannedInputBytes.ContainsKey($bound)) { return $bound }
    $held = $null
    $script:holdOpenError = $null
    $physical = Get-PhysicalPath $full 0 ([ref]$held)
    if ($null -eq $physical -or $held -isnot [IO.FileStream]) {
        if ($held -is [IDisposable]) { $held.Dispose() }
        # r21 (adversary pass 2 A1): an existing file the scan could not open is an I/O error (its cause kept), so a splice source that
        # cannot be opened is a splice finding (Get-SpliceCallSites), as a read that fails is; any other input still ends the run.
        if ($null -ne $script:holdOpenError) {
            throw [System.IO.IOException]::new("the input '$full' cannot be opened for reading ($($script:holdOpenError.Message)), so the scan cannot hold the file it names", $script:holdOpenError)
        }
        throw "the input '$full' crosses more than 32 links, steps through a link with '..' or reaches no file, so the scan cannot hold the file it names"
    }
    # r21 (r20 adversary pass 3 A1): until Register-HeldInput takes it (holds it until Close-ScannedInputs, or disposes it), the handle is
    # this function's: a binding that throws, or a read that throws (CopyTo on a byte range another handle locked), released it nowhere,
    # and Close-ScannedInputs closes only registered handles, so a caller that caught the error kept the input locked against writers.
    try {
        Register-CallPathBinding $full $physical
        if ($script:scannedInputBytes.ContainsKey($physical)) { return $physical }
        $bytes = Read-AllStreamBytes $held
        $hash = [Convert]::ToHexString([Security.Cryptography.SHA256]::HashData([byte[]]$bytes))
        $taken = $held
        $held = $null
        Register-HeldInput $physical $taken $bytes $hash
        return $physical
    } finally { if ($held -is [IDisposable]) { $held.Dispose() } }
}

function Register-HeldInput([string]$Physical, $Held, [byte[]]$Bytes, [string]$Hash) {
    # r19 pass 2 A1: keeps $Held (read sharing only) until Close-ScannedInputs, with the bytes read from it and their hash. A file already
    # held keeps its first handle and bytes, and must hash alike (it cannot change while held; a mismatch ends the run).
    $first = $null
    if ($script:scannedInputHashes.TryGetValue($Physical, [ref]$first)) {
        if ($Held -is [IDisposable]) { $Held.Dispose() }
        if (-not [string]::Equals($first, $Hash, [StringComparison]::Ordinal)) { throw "the input '$Physical' was read with two different byte sequences, so the verdict does not describe it" }
        return
    }
    $script:heldInputs.Add($Held)
    $script:scannedInputBytes[$Physical] = $Bytes
    $script:scannedInputHashes[$Physical] = $Hash
}

function Get-ScannedInputText([string]$Path) {
    # r19 pass 2 A1: the text of a generator, template or splice source, decoded (UTF-8, a byte order mark honoured, as ReadAllText reads
    # it) from the bytes held at its first read.
    $physical = Register-ScannedInput $Path
    return [IO.StreamReader]::new([IO.MemoryStream]::new([byte[]]$script:scannedInputBytes[$physical]), [Text.UTF8Encoding]::new($false), $true).ReadToEnd()
}

function Close-ScannedInputs {
    # r19 pass 1 A1: releases every input Register-ScannedInput holds, once the verdict is written.
    # r21 (r20 adversary pass 3 A1 class): one handle whose Dispose throws no longer strands the handles after it.
    foreach ($held in @($script:heldInputs)) { if ($held -is [IDisposable]) { try { $held.Dispose() } catch { } } }
    $script:heldInputs.Clear()
}

function Register-CallPathBinding([string]$Spelling, $Physical) {
    # r19 (sol r17 pass 2 A2 sibling): the file a call's spelled -ModulePath opened when the scan bound the call ('' for none).
    $first = $null
    if (-not $script:callPathBindings.TryGetValue($Spelling, [ref]$first)) { $script:callPathBindings[$Spelling] = [string]$Physical }
    elseif (-not [string]::Equals($first, [string]$Physical, [StringComparison]::Ordinal)) { throw "the -ModulePath '$Spelling' opened '$first' and then '$Physical' during the scan, so the call's module is not one file" }
}

# r20 (adversary pass 2 A2): every hold is taken from here on (the module reads below, then each generator, template and splice
# source), and every one is released when the scan ends, with its verdict or without one: a missing template, an unreadable input or a
# failed end check threw past the one Close-ScannedInputs after the verdict, and a caller that dot-sourced the scan and caught the error
# kept the earlier modules locked against writers. The finally at the end of the file closes them on every path.
try {
foreach ($modulePath in $ModulePath) {
    $key = Get-RepoRelativePath $modulePath
    # r10 (sol r9 pass 10 A1): a module is the FILE: a second spelling of one already read (A.psm1 and a.psm1 on a case-insensitive
    # directory) is that module again, not a second one that makes every default call and every name it defines ambiguous.
    # r19 pass 2 A3: a spelling named again is that module again, skipped before any read; a new spelling of a module already read is
    # bound to it without reading it again (its bytes are held, so they cannot differ). n repeats of one module no longer read it n times.
    $moduleSpelling = (Resolve-Path -LiteralPath $modulePath).ProviderPath
    if (-not $seenModuleSpellings.Add($moduleSpelling)) { continue }
    $alreadyRead = Get-PhysicalPath $moduleSpelling
    if ($null -ne $alreadyRead -and $modulePhysicalPaths.ContainsKey($alreadyRead)) { Register-CallPathBinding $moduleSpelling $alreadyRead; continue }
    $moduleFile = Read-ModuleFile $modulePath -Keep
    $physical = $moduleFile.physical
    # r12 (sol r12 pass 1 A1): a module with no physical identity (more than 32 links, or no file answers) is never read or bound; it is
    # reported like a module that does not parse, so the run cannot pass on it.
    # r12 pass 2 A7: it ends the run nonzero with no verdict, as a module that vanishes before its read always did; a JSON verdict that
    # exits 0 would let a caller that reads only the exit code pass on it.
    if ($null -eq $physical) { throw "the -ModulePath '$modulePath' crosses more than 32 links, steps through a link with '..', reaches no file, or changed between resolution and read, so the scan cannot read the module it names" }
    # r19 pass 1 A1, pass 2 A1: the module stays held from its read to the verdict on the very handle Read-ModuleFile read it from
    # (-Keep), so there is no gap between the read and the hold.
    Register-HeldInput $physical $moduleFile.held $moduleFile.bytes $moduleFile.bytesSha256
    # r19 pass 1 A2: every spelling (a second one of a module already read, and in template-only mode too) must still open this file at
    # the end of the scan: a junction on it retargeted after the read hands the extractor another module (Assert-ScanInputsUnchanged).
    Register-CallPathBinding $moduleSpelling $physical
    if (Test-ModuleReadSeen $modulePhysicalPaths $physical $moduleFile.bytesSha256 $modulePath) { continue }
    # r10 (sol r10 pass 11 A5): two DIFFERENT files can get one repo-relative label (the repo prefix is cut ignoring case, so
    # C:\case\Repo\M.psm1 and C:\case\repo\M.psm1 in a case-sensitive directory are both 'M.psm1'); the later one is keyed by its full
    # on-disk path instead of overwriting the first module's text, path and tree.
    if ($moduleTexts.Contains($key)) { $key = $physical -replace '\\', '/' }
    $moduleTexts[$key] = $moduleFile.text
    $moduleFullPaths[$key] = $physical
    # r9 rule 1: a generator imports these modules, and their top-level code runs in its session, so a reference to
    # $PSDefaultParameterValues in one rebinds an extractor call as one in the generator does.
    $moduleTokens = $null; $moduleErrors = $null
    # r2 (r1 pass 3 A16): parsed under its own file name, so a .ps1 helper on -ModulePath is read as a .ps1 (S2) as a template is.
    $moduleAst = [System.Management.Automation.Language.Parser]::ParseInput($moduleTexts[$key], $moduleFullPaths[$key], [ref]$moduleTokens, [ref]$moduleErrors)
    # r10: the aliases its top-level code defines are the generator's aliases too (Get-AliasContext -Imported).
    $moduleAsts[$key] = $moduleAst
    # r7 (declared guard contract, Parser clause; pass 7 A13): a module that does not parse is a finding, never a silent pass. Its
    # partial tree may miss the aliases, defaults and prefixes the binding rules read, and the extractor's regex can still cut a clean
    # body out of it. Reported below, in `violations` without -SpliceSource and in splicedViolations with it.
    foreach ($moduleError in @($moduleErrors)) { $moduleParseErrors.Add([pscustomobject]@{ source = $key; line = $moduleError.Extent.StartLineNumber; text = $moduleError.Message }) }
}
# ATTR3-SCAN-UNBOUNDED-SOUNDNESS-1: the modules' -Prefix values (E5) and their AttrCudaModulePath bindings (S4) are read from these trees.
# r12 (sol r12 pass 1 A2): every Keys / Values read of a module map goes through PSBase: PowerShell's member lookup on a dictionary
# answers a KEY before the property, so a module labelled 'Values' or 'Keys' (a file of that name at the repository root) would stand in
# for the whole collection.
$script:prefixModuleAsts = @($moduleAsts.PSBase.Values)
# r10: a [string[]], so Invoke-Scan's [string[]] parameter receives this same object and Get-KnownCommandSet builds its set once per run.
# r12 (pass 1 A4): from the captured trees (Get-AstFunctionNames), the bytes the module's text, tree and identity came from.
$moduleFunctions = [string[]]@($moduleAsts.PSBase.Values | ForEach-Object { Get-AstFunctionNames $_ })
# r10: the aliases the modules' top-level code defines, read together until nothing is added (adversary A1: an alias of Set-Alias
# one module defines can define the alias another module uses), so a chain across modules is followed like one inside a file.
for ($pass = 0; $pass -lt 8; $pass++) {
    # r19 (sol r18 pass 3 A2 sibling): the imported alias map is keyed by the modules' alias names, so it is read through PSBase too.
    $before = @($script:importedAliases.map.PSBase.Values | ForEach-Object { @($_).Count } | Measure-Object -Sum).Sum + $script:importedAliases.wildcard.Count
    foreach ($moduleKey in @($moduleAsts.PSBase.Keys)) {
        # r10 (sol r9 pass 10 A2 sibling): read as an overlay and merged in place, so n modules of one alias each copy n entries in all,
        # not the whole imported map per module.
        # r19 pass 1 A4 sibling: the shared wildcard list itself, not an `@(...)` copy per module.
        $moduleAliases = Get-AliasDefinitions $moduleAsts[$moduleKey] $script:importedAliases.map $script:importedAliases.wildcard -TopLevelOnly -Overlay
        foreach ($ownKey in @($moduleAliases.map.own.PSBase.Keys)) {
            if (-not $script:importedAliases.map.ContainsKey($ownKey)) { $script:importedAliases.map[$ownKey] = $moduleAliases.map.own[$ownKey]; continue }
            foreach ($ownTarget in $moduleAliases.map.own[$ownKey]) { [void]$script:importedAliases.map[$ownKey].Add($ownTarget) }
        }
        $script:importedAliases.wildcard = $moduleAliases.wildcard
        if ($moduleAliases.problem -and -not $script:importedAliases.problem) { $script:importedAliases.problem = "$($moduleAliases.problem) ($moduleKey)" }
    }
    $after = @($script:importedAliases.map.PSBase.Values | ForEach-Object { @($_).Count } | Measure-Object -Sum).Sum + $script:importedAliases.wildcard.Count
    if ($after -eq $before) { break }
    if ($pass -eq 7 -and -not $script:importedAliases.problem) { $script:importedAliases.problem = 'aliases of alias commands the scan stopped following after eight passes' }
}
$script:importedAliasesFinal = $true
# r2 (r1 pass 3 A8): the modules' -Prefix values, read once the aliases they import with are known; each tree's alias census reads them.
$script:censusModulePrefixes = @(foreach ($moduleKey in @($moduleAsts.PSBase.Keys)) { (Read-TreeImportPrefixes $moduleAsts[$moduleKey] $script:importedAliases.map $script:importedAliases.wildcard).list })

foreach ($generator in $GeneratorPath) {
    $text = Get-ScannedInputText $generator
    $match = [regex]::Match($text, "(?s)\`$template = @'\r?\n(.*?)\r?\n'@")
    if (-not $match.Success) {
        $violations.Add([ordered]@{ source = $generator; line = 0; rule = 'template'; text = ''; reason = 'no $template here-string found' })
        continue
    }
    # Placeholders (__NAME__) are substituted by the generator, some outside quotes; a neutral
    # variable keeps the template parseable without granting it any proof.
    # DUAL-VENUE-EVIDENCE-1: __SCRATCH_ROOT__ is the job's trusted provisioning boundary (C:\mlvtmp
    # for bachelor, the venue table's scratchRoot for another venue -- the generator validates it
    # against the same drive-path allowlist as -AgentRoot). The scan proves the template's SHAPE, so it
    # reads that token as the literal boundary the R2/R5 rules name, not as an unproven placeholder.
    $shapeText = $match.Groups[1].Value.Replace('__SCRATCH_ROOT__', 'C:\mlvtmp')
    Invoke-Scan $generator ([regex]::Replace($shapeText, '__[A-Z0-9_]+__', '$attrCudaPlaceholder')) $moduleFunctions -FileName "$generator.template.ps1"
}
foreach ($file in $TemplateFile) {
    $templateName = if ([IO.Path]::GetExtension($file) -ieq '.ps1') { $file } else { "$file.template.ps1" }
    Invoke-Scan $file (Get-ScannedInputText $file) $moduleFunctions -FileName $templateName
}
# ATTR3-SCAN-UNBOUNDED-SOUNDNESS-1 r1 pass 2 A6: with no -SpliceSource the modules are still judged (an escape or a defaults reference in one
# is a route for every call that imports it); the finding goes to `violations` because splicedViolations is empty in this mode.
if ($SpliceSource.Count -eq 0) {
    foreach ($moduleError in $moduleParseErrors) {
        $violations.Add([ordered]@{ source = $moduleError.source; line = $moduleError.line; rule = 'parse'; text = $moduleError.text; reason = 'a -ModulePath module does not parse; its partial tree cannot prove the bindings a template reads' })
    }
    foreach ($key in @($moduleAsts.PSBase.Keys)) {
        $null = Get-AliasContext $moduleAsts[$key] -Imported
        $moduleDefaults = Get-DefaultParameterValuesReference $moduleAsts[$key]
        if ($null -ne $moduleDefaults) {
            $violations.Add([ordered]@{ source = $key; line = $moduleDefaults.Ast.Extent.StartLineNumber; rule = 'unproven-binding'; text = $key
                                         reason = (Get-BoundedReason "the module refers to `$PSDefaultParameterValues or holds a route ($(Get-BoundedReason $moduleDefaults.Reason)), so a call that imports it binds the way the route says") })
        }
    }
}

# ---- spliced helper bodies (-SpliceSource) ----
$spliced = [System.Collections.Generic.List[object]]::new()
$splicedViolations = [System.Collections.Generic.List[object]]::new()

function Add-SpliceFinding([string]$Source, [int]$Line, [string]$Function, [string]$Text, [string]$Reason, [string]$Token = 'splice') {
    # -Token 'unproven-binding' marks the r9 class: the module (or default) a call binds to cannot be proven statically.
    $splicedViolations.Add([ordered]@{ source = $Source; module = ''; function = $Function; line = $Line; rule = 'splice'; token = $Token; origin = ''; text = $Text; reason = (Get-BoundedReason $Reason) })
}

function Get-PsScriptRootRebinding($Root) {
    # '' when $PSScriptRoot is provably the automatic value in this file, otherwise a short description of the first thing that
    # could rebind it. Any scope qualifier counts (`$script:PSScriptRoot = ...`), and so does every way a variable gets a value:
    # an assignment (plain, typed, compound), a multi-target assignment, a foreach variable, [ref], -OutVariable and its
    # relatives, a parameter, Set-Variable / New-Variable / Remove-Variable / Clear-Variable (a computed name could be it), and
    # the variable: drive. `Join-Path $PSScriptRoot '<child>'` is the generator's directory only while none of these appears.
    if (@(Get-AssignmentsTo $Root 'PSScriptRoot').Count -gt 0) { return 'an assignment' }
    if (@(Get-DataStatementsBinding $Root 'PSScriptRoot').Count -gt 0) { return 'a data statement' }
    if (@(Get-OtherBindings $Root 'PSScriptRoot' -SkipVariableParameters).Count -gt 0) { return 'a parameter, loop variable, multi-target assignment or [ref]' }
    # r9: every other route (a variable parameter by any prefix its command accepts, the variable cmdlets including Get-Variable, the
    # variable: drive, the session-state API) is one shared model, the one an R5 receiver and $PSDefaultParameterValues use too.
    return (Get-VariableRouteBinding $Root 'PSScriptRoot')
}

function Get-SpliceModuleBinding($Call, [string]$SourceDir, [string]$RootRebinding = '', [string]$DefaultsReference = '') {
    # Which module the extractor will read for this call: kind 'default' (no -ModulePath, or an empty / blank /
    # $null one: the extractor's own module), 'path' (a rooted literal or Join-Path $PSScriptRoot '<child>': bound
    # by FULL path), 'dynamic' (any other expression) or 'unsupported' (a call shape whose -ModulePath cannot be
    # read, so the binding is unknown: reported as an unproven-binding finding).
    # r9 rule 1 (sol r8): a $PSDefaultParameterValues entry binds -ModulePath, -Name or Join-Path's arguments that the call does not
    # name ('Get-AttrCudaEmbeddedFunctionSource:ModulePath', '*:ModulePath', 'Join-Path:AdditionalChildPath'), so with any reference to
    # it in the file no call there binds the way its text reads.
    # r10: the call's own shape is read first and its reason kept, so a defaults reference adds to it ('relative', 'module-qualified')
    # instead of hiding it.
    $shapeBinding = Get-SpliceCallShapeBinding $Call $SourceDir $RootRebinding
    if (-not $DefaultsReference) { return $shapeBinding }
    # One route (a computed Set-Variable name, the session-state API) can reach both variables; the reason names each one it reaches.
    $alsoRoot = if ($RootRebinding -and $shapeBinding.reason -notmatch 'PSScriptRoot is rebound') { "; `$PSScriptRoot may be rebound too (via $RootRebinding)" } else { '' }
    $shape = if ($shapeBinding.kind -eq 'unsupported') { "$($shapeBinding.reason); and " } else { '' }
    return [pscustomobject]@{ kind = 'unsupported'; path = ''; reason = "${shape}the file that holds the call refers to `$PSDefaultParameterValues ($DefaultsReference), whose defaults can bind -ModulePath, -Name or Join-Path's arguments at run time$alsoRoot" }
}

function Get-SpliceCallShapeBinding($Call, [string]$SourceDir, [string]$RootRebinding = '') {
    # Get-SpliceModuleBinding without the $PSDefaultParameterValues rule: what the call's own text binds.
    # r9 rule 3: PowerShell binds an abbreviated parameter by prefix against the extractor's parameter set as it is at run time, which
    # this scan does not prove (a module-qualified or replaced extractor, or one more parameter, changes what -Mod or -Na selects).
    # Only the exact name or a declared alias of a parameter the extractor has is read; anything else is an unproven binding.
    $exactSpellings = @('Name', 'ModulePath', 'Verbose', 'vb', 'Debug', 'db', 'ErrorAction', 'ea', 'WarningAction', 'wa', 'InformationAction', 'infa',
                        'ErrorVariable', 'ev', 'WarningVariable', 'wv', 'InformationVariable', 'iv', 'OutVariable', 'ov', 'OutBuffer', 'ob',
                        'PipelineVariable', 'pv', 'ProgressAction', 'proga')
    foreach ($element in $Call.CommandElements) {
        if ($element -is [System.Management.Automation.Language.CommandParameterAst] -and $exactSpellings -inotcontains $element.ParameterName) {
            return [pscustomobject]@{ kind = 'unsupported'; path = ''; reason = "the call names -$($element.ParameterName), which is not the exact name or an alias of an extractor parameter, so the parameter it binds by prefix is unproven" }
        }
    }
    foreach ($element in $Call.CommandElements) {
        if ($element -is [System.Management.Automation.Language.VariableExpressionAst] -and $element.Splatted) {
            return [pscustomobject]@{ kind = 'unsupported'; path = ''; reason = 'the call splats arguments, which can hide a -ModulePath' }
        }
    }
    # -Name is position 0 and -ModulePath position 1, so a second positional argument binds -ModulePath.
    $expectedPositional = if ((Get-NamedArguments $Call @('Name')).Count -eq 0) { 1 } else { 0 }
    # The aliases -vb and -db are switches too; read as value parameters they would swallow the positional path.
    if ((Get-PositionalCount $Call @('Verbose', 'Debug', 'vb', 'db')) -gt $expectedPositional) {
        return [pscustomobject]@{ kind = 'unsupported'; path = ''; reason = 'the call passes a positional argument after -Name, which binds -ModulePath by position' }
    }
    $modulePaths = Get-NamedArguments $Call @('ModulePath')
    if ($modulePaths.Count -eq 0) { return [pscustomobject]@{ kind = 'default'; path = ''; reason = '' } }
    if ($modulePaths.Count -gt 1 -or $null -eq $modulePaths[0]) {
        return [pscustomobject]@{ kind = 'unsupported'; path = ''; reason = '-ModulePath is repeated or has no value' }
    }
    # Only two exact shapes are read as a path: a rooted string literal, and `Join-Path $PSScriptRoot '<child>'`
    # (resolved against the directory of the file that holds the call). Anything else, however path-like its
    # contents, is a computed value. An empty, blank or $null value makes the extractor use its default module.
    $node = $modulePaths[0]
    while ($true) {
        if ($node -is [System.Management.Automation.Language.ParenExpressionAst]) { $node = $node.Pipeline; continue }
        if ($node -is [System.Management.Automation.Language.PipelineAst] -and $node.PipelineElements.Count -eq 1) { $node = $node.PipelineElements[0]; continue }
        # A redirection (`'C:\x\Clean.psm1' > $null`) discards the value: the extractor receives nothing, so it is not that path.
        if ($node -is [System.Management.Automation.Language.CommandExpressionAst] -and $node.Redirections.Count -eq 0) { $node = $node.Expression; continue }
        break
    }
    $dynamic =[pscustomobject]@{ kind = 'dynamic'; path = ''; reason = '' }
    if ($node -is [System.Management.Automation.Language.VariableExpressionAst] -and -not $node.Splatted -and $node.VariablePath.UserPath -ieq 'null') {
        return [pscustomobject]@{ kind = 'default'; path = ''; reason = '' }
    }
    $child = $null
    if ($node -is [System.Management.Automation.Language.StringConstantExpressionAst]) {
        if ([string]::IsNullOrWhiteSpace([string]$node.Value)) { return [pscustomobject]@{ kind = 'default'; path = ''; reason = '' } }
        # Fully qualified, not merely rooted: 'C:Clean.psm1' (drive-relative) and '\Clean.psm1' (root-relative) are rooted
        # yet resolve against the working directory of whoever runs them.
        if (-not [IO.Path]::IsPathFullyQualified([string]$node.Value)) {
            return [pscustomobject]@{ kind = 'unsupported'; path = ''; reason = '-ModulePath is a relative literal path, which depends on the working directory' }
        }
        try { return [pscustomobject]@{ kind = 'path'; path = [IO.Path]::GetFullPath([string]$node.Value); reason = '' } }
        catch { return [pscustomobject]@{ kind = 'unsupported'; path = ''; reason = '-ModulePath is not a valid path' } }
    }
    if ($node -is [System.Management.Automation.Language.CommandAst] -and $node.GetCommandName() -ieq 'Join-Path' -and $node.InvocationOperator -eq 'Unknown' -and $node.Redirections.Count -eq 0) {
        $parts = @($node.CommandElements | Select-Object -Skip 1)
        if ($parts.Count -eq 2 -and @($parts | Where-Object { $_ -is [System.Management.Automation.Language.CommandParameterAst] }).Count -eq 0 -and
            $parts[0] -is [System.Management.Automation.Language.VariableExpressionAst] -and $parts[0].VariablePath.UserPath -ieq 'PSScriptRoot' -and
            $parts[1] -is [System.Management.Automation.Language.StringConstantExpressionAst] -and -not [string]::IsNullOrWhiteSpace([string]$parts[1].Value)) {
            $child = [string]$parts[1].Value
        }
    }
    if ($null -ne $child -and $RootRebinding) {
        $rebound = '$PSScriptRoot is rebound in the file that holds the call (via ' + $RootRebinding + '), so Join-Path $PSScriptRoot ''' + $child + ''' is not the generator''s own directory'
        return [pscustomobject]@{ kind = 'unsupported'; path = ''; reason = $rebound }
    }
    if ($null -ne $child -and $SourceDir) {
        try { return [pscustomobject]@{ kind = 'path'; path = [IO.Path]::GetFullPath((Join-Path $SourceDir $child)); reason = '' } }
        catch { return [pscustomobject]@{ kind = 'unsupported'; path = ''; reason = '-ModulePath is not a valid path' } }
    }
    return $dynamic
}

function Test-FlatNameList($Ast, [bool]$Top) {
    # True when $Ast is a string constant, or (only at the top, where @( ) of one statement is the list itself) a comma list or
    # an @( ) of statements whose every element is a string constant. Parentheses around a string are transparent; a collection
    # inside the list is not, because PowerShell converts it to ONE string for a [string[]] parameter.
    while ($true) {
        if ($Ast -is [System.Management.Automation.Language.ParenExpressionAst]) { $Ast = $Ast.Pipeline; continue }
        if ($Ast -is [System.Management.Automation.Language.PipelineAst] -and $Ast.PipelineElements.Count -eq 1) { $Ast = $Ast.PipelineElements[0]; continue }
        if ($Ast -is [System.Management.Automation.Language.CommandExpressionAst] -and $Ast.Redirections.Count -eq 0) { $Ast = $Ast.Expression; continue }
        break
    }
    if ($Ast -is [System.Management.Automation.Language.StringConstantExpressionAst]) { return $true }
    if (-not $Top) { return $false }
    if ($Ast -is [System.Management.Automation.Language.ArrayExpressionAst]) {
        $statements = @($Ast.SubExpression.Statements)
        if ($statements.Count -eq 1) { return (Test-FlatNameList $statements[0] $true) }
        return (@($statements | Where-Object { -not (Test-FlatNameList $_ $false) }).Count -eq 0)
    }
    if ($Ast -is [System.Management.Automation.Language.ArrayLiteralAst]) {
        return (@($Ast.Elements | Where-Object { -not (Test-FlatNameList $_ $false) }).Count -eq 0)
    }
    return $false
}

$script:moduleReplacementByName = [System.Collections.Generic.Dictionary[string, object]]::new([StringComparer]::Ordinal)

function Get-ModuleReplacementForName([string]$ModuleKey, $ModuleAst, [string]$Name) {
    # The first top-level definition in a -ModulePath module that replaces the one command $Name (Get-ShadowingDefinitions with that
    # name; the extractor's own `function` definition and anything inside a function do not count), or $null; read once per module and
    # name. r9 (sol r7 P9-A6): Get-ShadowKind is monotone in its names (each branch ORs a per-name test, or does not read the names), so
    # a node shadows a SET of names exactly when it shadows one of them, and the first node for the set is the one with the lowest walk
    # Order among the first nodes of its names. The node a result reports, and so the filter below, does not depend on the name.
    $cacheKey = "$ModuleKey`0$Name"
    if ($script:moduleReplacementByName.ContainsKey($cacheKey)) { return $script:moduleReplacementByName[$cacheKey] }
    $first = @(Get-ShadowingDefinitions $ModuleAst @($Name) | Where-Object {
        if ($_.Ast -is [System.Management.Automation.Language.FunctionDefinitionAst] -and (Get-BareCommandName $_.Ast.Name) -eq 'get-attrcudaembeddedfunctionsource') { return $false }
        return (-not (Test-InsideFunctionDefinition $_.Ast)) } | Select-Object -First 1)
    $answer = if ($first.Count -gt 0) { $first[0] } else { $null }
    $script:moduleReplacementByName[$cacheKey] = $answer
    return $answer
}

$script:firstModuleReplacement = [System.Collections.Generic.Dictionary[string, object]]::new([StringComparer]::Ordinal)
$script:firstModuleReplacementKeys = $null

function Get-FirstModuleReplacement([string]$Name) {
    # r18 (sol r17 pass 3 A2): the first -ModulePath module, in module order, whose top level replaces $Name (Get-ModuleReplacementForName):
    # @{ index; key; candidate }, or $null; each name walks the modules once per run (the module list is fixed once the modules are read).
    $known = $null
    if ($script:firstModuleReplacement.TryGetValue($Name, [ref]$known)) { return $known }
    if ($null -eq $script:firstModuleReplacementKeys) { $script:firstModuleReplacementKeys = [string[]]@($moduleAsts.PSBase.Keys) }
    $found = $null
    for ($i = 0; $i -lt $script:firstModuleReplacementKeys.Count; $i++) {
        $script:scanCost.moduleReplacementWork++
        $moduleKey = $script:firstModuleReplacementKeys[$i]
        $candidate = Get-ModuleReplacementForName $moduleKey $moduleAsts[$moduleKey] $Name
        if ($null -ne $candidate) { $found = @{ index = $i; key = $moduleKey; candidate = $candidate }; break }
    }
    $script:firstModuleReplacement[$Name] = $found
    return $found
}

function Test-PrefixedExtractorName($Command, $Names) {
    # r15 (sol r15 pass 2 A2): true when the tree that holds $Command has an Import-Module -Prefix the scan cannot read (Get-CommandPrefixes
    # .problem) and one of $Names (the command's name and what it resolves to) has the shape Get-<prefix>AttrCudaEmbeddedFunctionSource,
    # which an unread prefix may peel back to the extractor.
    $prefixes = Get-CommandPrefixes $Command
    if (-not $prefixes.problem) { return $false }
    foreach ($candidate in @($Names)) {
        $bare = ([string]$candidate).Substring(([string]$candidate).LastIndexOf('\') + 1)
        if ($bare -match '^(?i)get-.+attrcudaembeddedfunctionsource$') { return $true }
    }
    return $false
}

function Get-SpliceCallSites([string]$Path) {
    # Every Get-AttrCudaEmbeddedFunctionSource call in the file, with the literal function names it asks for.
    $tokens = $null; $errors = $null
    # r19 (sol r17 pass 2 A2 sibling): its bytes are recorded as it is read, and checked again at the end of the scan. r19 pass 2 A1:
    # parsed from the bytes held at that read (Get-ScannedInputText), under the name ParseFile gave it, never by reopening the spelling.
    $sourcePath = (Resolve-Path -LiteralPath $Path).ProviderPath
    $source = Get-RepoRelativePath $Path
    # r21 (adversary pass A2): a file the read cannot complete (a byte range another handle locked, access denied mid-read) is a splice
    # finding, as ParseFile's read error was before the read moved to the held bytes; it no longer ends the scan with no verdict. Only an
    # I/O or access error is a finding: a file that changes, reaches no file or crosses too many links still ends the run nonzero.
    $sourceText = $null
    try { $sourceText = Get-ScannedInputText $Path }
    catch {
        $readError = $null
        for ($cause = $_.Exception; $null -ne $cause; $cause = $cause.InnerException) {
            if ($cause -is [System.IO.IOException] -or $cause -is [System.UnauthorizedAccessException]) { $readError = $cause; break }
        }
        if ($null -eq $readError) { throw }
        Add-SpliceFinding $source 0 '' (Get-BoundedReason $readError.Message) 'splice source does not parse (it cannot be read); its splice call sites cannot be enumerated'
        return
    }
    $ast = [System.Management.Automation.Language.Parser]::ParseInput($sourceText, $sourcePath, [ref]$tokens, [ref]$errors)
    $sourceDir = Split-Path -Parent (Resolve-Path -LiteralPath $Path).ProviderPath
    foreach ($err in @($errors)) {
        Add-SpliceFinding $source $err.Extent.StartLineNumber '' $err.Message 'splice source does not parse; its splice call sites cannot be enumerated'
    }
    # r10: the source's aliases, and the ones the -ModulePath modules' top-level code defines, before any rule reads a command name.
    $null = Get-AliasContext $ast -Imported
    # The binding below evaluates Join-Path, and the call itself is Get-AttrCudaEmbeddedFunctionSource: a source that
    # defines its own version of either (or of Split-Path / New-Object) makes the scan's evaluation say nothing about it.
    foreach ($shadow in @(Get-ShadowingDefinitions $ast @('Join-Path', 'Split-Path', 'New-Object', 'Get-AttrCudaEmbeddedFunctionSource'))) {
        $shadowText = Get-AstSnippet $shadow.Ast 160
        Add-SpliceFinding $source $shadow.Ast.Extent.StartLineNumber '' $shadowText (Get-ShadowReason $shadow.Kind ', so the module binding it computed cannot be trusted')
    }
    # r11 (r10 adversary A2): an alias a -ModulePath module's top-level code defines (`Set-Alias Join-Path Redirect -Scope Global`)
    # replaces, in the importing source, the command the scan evaluates (Join-Path for the binding, the extractor itself), so every
    # call there binds the way the replacement says, not the way its text reads. The source's own aliases are the shadow rule above.
    $importedReplacement = ''
    foreach ($evaluated in @('Join-Path', 'Split-Path', 'New-Object', 'Get-AttrCudaEmbeddedFunctionSource')) {
        $script:aliasClosureOverflow = $false
        $runsAs = @(Resolve-CommandNames $evaluated $script:importedAliases.map $script:importedAliases.wildcard | Where-Object { $_ -ne $evaluated.ToLowerInvariant() })
        # r11: a closure past the limit is unreadable, so it may run as anything.
        if ($script:aliasClosureOverflow) { $script:aliasClosureOverflow = $false; $importedReplacement = "an alias a -ModulePath module defines makes $evaluated resolve into more than $($script:aliasClosureLimit) names"; break }
        if ($runsAs.Count -gt 0) { $importedReplacement = "an alias a -ModulePath module defines makes $evaluated run as $($runsAs -join ', ')"; break }
    }
    # r11 adversary pass 2 (A3): so does a function a -ModulePath module defines under that name (`function Join-Path { ... }`, exported).
    # The extractor's own definition is the extractor module itself, which the default-module rule already judges. A function defined
    # inside another function is local to it when it runs (a spliced body's own shadow, judged by R1), so only a top-level one counts.
    # r12 adversary A1: and so does one it defines through the function: drive (`Set-Item function:global:Join-Path -Value { ... }`,
    # `$function:Join-Path = { ... }`): the module's top level is judged by the same shadow model as the source's own code.
    # r12c adversary A1: and so does one an Import-Module -Prefix renames into it (`function Join-ath` imported with -Prefix P).
    # r9 (sol r7 P9-A6): the modules' share is read once ($script:prefixModuleAsts holds the same trees as $moduleAsts.Values).
    $evaluatedNames = Get-PrefixRenamedNames @($ast) @('Join-Path', 'Split-Path', 'New-Object', 'Get-AttrCudaEmbeddedFunctionSource') $script:prefixModuleAsts
    if (-not $importedReplacement -and $null -eq $evaluatedNames) {
        $importedReplacement = "an Import-Module that splats or names a -Prefix that is not a string constant may rename a command into one the scan evaluates"
    }
    # r9 (sol r7 P9-A6): the module walk below depends only on the module trees (fixed for the run) and on $evaluatedNames, so its answer
    # is kept per distinct set of evaluated names; n sources that evaluate the same names walk the modules once, not n times.
    $replacementKey = $null
    if (-not $importedReplacement) {
        $sortedNames = [string[]]@($evaluatedNames)
        [Array]::Sort($sortedNames, [StringComparer]::Ordinal)
        $replacementKey = $sortedNames -join "`0"
        if ($script:moduleReplacementMemo.ContainsKey($replacementKey)) { $importedReplacement = $script:moduleReplacementMemo[$replacementKey]; $replacementKey = $null }
    }
    if (-not $importedReplacement -and $null -ne $replacementKey) {
        # r12 adversary pass 2 (A2): the extractor too (`Set-Item function:global:Get-AttrCudaEmbeddedFunctionSource -Value { ... }`);
        # only its own `function` definition is the extractor module, judged by the default-module rule.
        # r9 (sol r7 P9-A6): read per NAME and merged by walk position (Get-ModuleReplacementForName).
        # r18 (sol r17 pass 3 A2): the modules are walked once per NAME, not once per new set of names. A source's own -Prefix values make a
        # new set of evaluated names (n subsets of a few prefixes, n sets), and each new set visited all n modules; the first module that
        # replaces each name is now kept per name (Get-FirstModuleReplacement), and a set takes, among its names, the earliest module and in
        # it the earliest walk position: the answer the module-by-module walk gave. The distinct names are bounded for the run: a peel
        # (Get-PrefixRenamedNames) removes a leading part of a name, so each one is a verb and a suffix of one of the four nouns, or a
        # suffix of one, and the module walks number at most that fixed set times the modules.
        $best = $null
        foreach ($evaluatedName in @($evaluatedNames)) {
            $script:scanCost.moduleReplacementWork++
            $first = Get-FirstModuleReplacement $evaluatedName
            if ($null -ne $first -and ($null -eq $best -or $first.index -lt $best.index -or ($first.index -eq $best.index -and $first.candidate.Order -lt $best.candidate.Order))) { $best = $first }
        }
        if ($null -ne $best) {
            $replacedText = Get-AstSnippet $best.candidate.Ast 120
            $importedReplacement = Get-BoundedReason "an alias or function a -ModulePath module defines ($($best.key)) replaces a command the scan evaluates ($replacedText)"
        }
        $script:moduleReplacementMemo[$replacementKey] = $importedReplacement
    }
    # r20 (adversary pass A2): both are copied into every call's reason below, so each is bounded once here.
    $rootRebinding = Get-BoundedReason (Get-PsScriptRootRebinding $ast)
    $defaults = Get-DefaultParameterValuesReference $ast
    $defaultsReference = if ($null -ne $defaults) { Get-BoundedReason $defaults.Reason } else { '' }
    # Command names are case-insensitive and a module-qualified name (<Module>\Get-AttrCudaEmbeddedFunctionSource)
    # resolves to the same command: compare the part after the last backslash, ignoring case.
    $extractorCalls = $ast.FindAll({
        param($n)
        if ($n -isnot [System.Management.Automation.Language.CommandAst]) { return $false }
        # r10 (adversary A2 sibling, A4): `& ('Get-AttrCudaEmbeddedFunctionSource')` and an alias the source defines for it are calls too.
        $commandName = Get-LiteralCommandName $n
        if ($null -eq $commandName) { return $false }
        if ($commandName.Substring($commandName.LastIndexOf('\') + 1) -ieq 'Get-AttrCudaEmbeddedFunctionSource') { return $true }
        $resolvedNames = @(Get-ResolvedCommandNames $n)
        # r15 (sol r15 pass 1 A2 sibling): a name whose alias closure is past the limit may be the extractor (the names read are partial):
        # it is a call site, and the alias rule below makes its binding unproven.
        if ($script:lastResolveOverflow) { return $true }
        if ($resolvedNames -contains 'get-attrcudaembeddedfunctionsource') { return $true }
        # r15 (sol r15 pass 2 A2, blocker): with a -Prefix the scan cannot read (`Import-Module M.psm1 -Prefix $p`), a name of the form
        # Get-<prefix>AttrCudaEmbeddedFunctionSource may be the extractor imported under that prefix: it is a call site (unproven below).
        return (Test-PrefixedExtractorName $n $resolvedNames)
    }, $true)
    # r15 (regression of the two rules above and below on this card's r3, r5, r11 and r12 pins): a call site that is only POSSIBLY the
    # extractor (an alias closure or a -Prefix the scan cannot read, or a call by `&` / `.` with no literal name) is reported so that it never
    # disappears from a file that would otherwise pass. When the file holds a call that IS the extractor and a file-wide reason
    # ($defaultsReference: an escape, runtime code, an alias or prefix problem) already makes every such call an unproven binding, the
    # file cannot pass and that reason names the cause, so the possible call adds no second finding.
    $genuineCalls = [System.Collections.Generic.HashSet[object]]::new([System.Collections.Generic.ReferenceEqualityComparer]::Instance)
    foreach ($candidateCall in $extractorCalls) {
        $candidateName = Get-LiteralCommandName $candidateCall
        if ($candidateName.Substring($candidateName.LastIndexOf('\') + 1) -ieq 'Get-AttrCudaEmbeddedFunctionSource' -or
            @(Get-ResolvedCommandNames $candidateCall) -contains 'get-attrcudaembeddedfunctionsource') { [void]$genuineCalls.Add($candidateCall) }
    }
    $fileFails = [bool]$defaultsReference -and $genuineCalls.Count -gt 0
    # r15 (sol r14 pass 3 A6, blocker): a call by `&` or `.` whose command name has no literal value never reached the list above, so a file
    # whose only extractor call is `& (('Get-AttrCuda','EmbeddedFunctionSource') -join '') -Name 'Probe'` had no call site and no finding.
    # Such a call is a finding when its name reduces to a string that runs the extractor (`$c = 'Get-AttrCuda' + '...'; & $c`, through the
    # file's aliases and -Prefix values), when that string's -Prefix peel is unreadable, or when the name is built only from literals the
    # scan cannot read (it may spell the extractor). A name that holds a run-time value (a parameter, a command result) is the declared limit.
    $unnamedCalls = if ($fileFails) { @() } else {
        @($ast.FindAll({ param($n) $n -is [System.Management.Automation.Language.CommandAst] -and $n.InvocationOperator -ne [System.Management.Automation.Language.TokenKind]::Unknown -and
                                   $n.CommandElements.Count -gt 0 -and $null -eq (Get-LiteralCommandName $n) }, $true))
    }
    foreach ($unnamed in $unnamedCalls) {
        $element = $unnamed.CommandElements[0]
        $reducedName = Get-VerifiedReduction $element (Get-TreeTop $unnamed)
        $why = ''
        # r20 (adversary pass A1 sibling): a name read past the depth bound may be the extractor.
        if ($null -eq $reducedName -and $script:lastReduceOverflow) { $why = "its command name nests or chains deeper than $($script:reduceDepthLimit) reads, so it may be the extractor" }
        if ($null -ne $reducedName -and $reducedName.kind -eq 'string') {
            $script:prefixPeelOverflow = $false
            $runsAs = @(Resolve-NameThroughContext $unnamed $reducedName.value)
            $bareReduced = $reducedName.value.Substring($reducedName.value.LastIndexOf('\') + 1)
            if ($script:prefixPeelOverflow) { $script:prefixPeelOverflow = $false; $why = "its command name ($($reducedName.value)) is one the -Prefix values peel into more than $($script:prefixPeelLimit) names" }
            # r15 (sol r15 pass 1 A2, blocker): the names read are a partial alias closure, so the extractor may be among the rest.
            elseif ($script:lastResolveOverflow) { $why = "its command name ($($reducedName.value)) is one its aliases resolve into more than $($script:aliasClosureLimit) names" }
            elseif ($bareReduced -ieq 'Get-AttrCudaEmbeddedFunctionSource' -or $runsAs -contains 'get-attrcudaembeddedfunctionsource') { $why = "its command name is built at run time ($($reducedName.value)) and runs the extractor" }
            elseif (Test-PrefixedExtractorName $unnamed (@($runsAs) + @($reducedName.value))) { $why = "its command name ($($reducedName.value)) may be the extractor imported under a -Prefix the scan cannot read" }
        }
        elseif ($null -eq $reducedName -and (Test-BuiltFromLiteralsOnly $element)) { $why = 'its command name is built from literals the scan cannot read, so it may be the extractor' }
        if (-not $why) { continue }
        $unnamedText = Get-AstSnippet $unnamed 160
        Add-SpliceFinding $source $unnamed.Extent.StartLineNumber '' $unnamedText "a call the scan cannot read by name may be an extractor call: $why, so the module and the bodies it reads cannot be bound" 'unproven-binding'
    }
    foreach ($call in $extractorCalls) {
        $text = Get-AstSnippet $call 160
        if (-not $genuineCalls.Contains($call)) {
            # Only possibly the extractor (an alias closure or a -Prefix the scan cannot read): never enumerated, reported unless the file
            # already fails at a real call (above).
            if ($fileFails) { continue }
            Add-SpliceFinding $source $call.Extent.StartLineNumber '' $text "a call the scan cannot read by name may be an extractor call: '$(Get-LiteralCommandName $call)' resolves through an alias closure or a -Prefix the scan cannot read, so the module and the bodies it reads cannot be bound" 'unproven-binding'
            continue
        }
        $named = Get-NamedArguments $call @('Name')
        $argument = $null
        if ($named.Count -eq 1) { $argument = $named[0] }
        elseif ($named.Count -eq 0 -and $call.CommandElements.Count -gt 1 -and $call.CommandElements[1] -isnot [System.Management.Automation.Language.CommandParameterAst]) { $argument = $call.CommandElements[1] }
        # A literal list is built only from string constants, @( ) / , and parentheses; any other node (a variable, a
        # + or -f expression, an index, a sub-expression, a command) computes the names, so they cannot be enumerated.
        $dynamic = $null -eq $argument -or @($argument.FindAll({
            param($n) -not (($n -is [System.Management.Automation.Language.StringConstantExpressionAst]) -or ($n -is [System.Management.Automation.Language.ArrayLiteralAst]) -or
                      ($n -is [System.Management.Automation.Language.ArrayExpressionAst]) -or ($n -is [System.Management.Automation.Language.StatementBlockAst]) -or
                      ($n -is [System.Management.Automation.Language.PipelineAst]) -or ($n -is [System.Management.Automation.Language.CommandExpressionAst]) -or
                      ($n -is [System.Management.Automation.Language.ParenExpressionAst]))
        }, $true)).Count -gt 0
        # A comma list inside a comma list (`(('Dan','ger'),'Safe')`) binds its inner list as ONE joined string, not as its elements.
        if (-not $dynamic -and @($argument.FindAll({ param($n) $n -is [System.Management.Automation.Language.ArrayLiteralAst] }, $true)).Count -gt 1) { $dynamic = $true }
        $names = @()
        if (-not $dynamic) {
            $names = @($argument.FindAll({ param($n) $n -is [System.Management.Automation.Language.StringConstantExpressionAst] }, $true) | ForEach-Object { [string]$_.Value })
            if ($argument -is [System.Management.Automation.Language.StringConstantExpressionAst]) { $names = @([string]$argument.Value) }
        }
        # r9 adversary A1: a collection inside the list (`@(@('Dan'; 'ger'), 'Safe')`) binds as ONE string joined by $OFS, whatever
        # node builds it, so only a string, or a flat list whose every element is a string, is a list of names.
        if (-not $dynamic -and -not (Test-FlatNameList $argument $true)) { $dynamic = $true }
        if ($dynamic -or $names.Count -eq 0) {
            Add-SpliceFinding $source $call.Extent.StartLineNumber '' $text 'the -Name list is not a literal list of function names, so the spliced bodies cannot be enumerated'
            continue
        }
        $callName = Get-LiteralCommandName $call
        $qualifier = if ($callName.Contains('\')) { $callName.Substring(0, $callName.LastIndexOf('\')) } else { '' }
        $bind = Get-SpliceModuleBinding $call $sourceDir $rootRebinding $defaultsReference
        if ($callName.Substring($callName.LastIndexOf('\') + 1) -ine 'Get-AttrCudaEmbeddedFunctionSource') {
            # Reached through an alias the source defines: which extractor (and so which module) it runs is not what the text names.
            # r15 (sol r15 pass 2 A2; pass 1 A2): or through a -Prefix, or an alias closure, the scan cannot read.
            $bind = [pscustomobject]@{ kind = 'unsupported'; path = ''; reason = "the extractor may be called through '$callName' (an alias the source defines, a -Prefix or an alias closure the scan cannot read), so the extractor it runs is unproven" }
        }
        if ($importedReplacement) {
            $prior = if ($bind.kind -eq 'unsupported') { "$($bind.reason); and " } else { '' }
            $bind = [pscustomobject]@{ kind = 'unsupported'; path = ''; reason = "${prior}$importedReplacement, so the module this call reads is unproven" }
        }
        [pscustomobject]@{ source = $source; line = $call.Extent.StartLineNumber; text = $text; names = $names; qualifier = $qualifier; bind = $bind }
    }
}

if ($SpliceSource.Count -gt 0) {
    # The modules were parsed, and their aliases read, before the templates were scanned (ATTR3-SCAN-UNBOUNDED-SOUNDNESS-1 r1 adversary A4).
    # r11 adversary A2: a module's reference to $PSDefaultParameterValues is judged only after every module's aliases are known, and
    # through them (`Set-Alias Fetch Get-Variable` in one module, `(Fetch P*Values).Value[...]` in another), so the module's alias
    # context is built -Imported before anything reads (and caches) it.
    foreach ($moduleError in $moduleParseErrors) {
        Add-SpliceFinding $moduleError.source $moduleError.line '' $moduleError.text 'a -ModulePath module does not parse; its partial tree cannot prove the bindings and bodies the splice calls read' 'parse'
    }
    foreach ($key in @($moduleAsts.PSBase.Keys)) {
        $null = Get-AliasContext $moduleAsts[$key] -Imported
        $moduleDefaults = Get-DefaultParameterValuesReference $moduleAsts[$key]
        if ($null -ne $moduleDefaults) {
            Add-SpliceFinding $key $moduleDefaults.Ast.Extent.StartLineNumber '' $key "the module refers to `$PSDefaultParameterValues ($($moduleDefaults.Reason)), whose defaults can bind any extractor call's -ModulePath or -Name at run time" 'unproven-binding'
        }
    }
    $entries = New-ModuleMap
    # The module the extractor reads when a call names no -ModulePath is the module that defines the extractor
    # ($script:AttrCudaModulePath). When no -ModulePath module defines it (a fixture), every module is a candidate.
    # Found by parsing, not by text, so a comment or a here-string that merely contains the definition does not count.
    $extractorModules = @($moduleTexts.PSBase.Keys | Where-Object { @(Get-AstFunctionNames $moduleAsts[$_]) -contains 'Get-AttrCudaEmbeddedFunctionSource' })
    # r15 (sol r15 pass 2 A6): the module keys are listed once (not per call site), a path binding is an index lookup
    # (Select-ModuleKeysByFullPath), and the modules that define a name are found once per candidate set and name ($definersMemo), so n
    # call sites against n modules cost n lookups, not n x n.
    $allModuleKeys = [string[]]@($moduleTexts.PSBase.Keys)
    $definersMemo = [System.Collections.Generic.Dictionary[string, object]]::new([StringComparer]::Ordinal)
    # r16 (sol r15 pass 3 A2 = pass 4 A2): each module's text is indexed ONCE (Get-ModuleDefinitionIndex), and the modules that define a
    # name are filed under it in module order ($definersByName), so a name's definers are a lookup, not a regex probe of every candidate
    # module per distinct name, and its body and line come from the index, not a second search and a count of the line breaks before it.
    $moduleDefinitions = [System.Collections.Generic.Dictionary[string, object]]::new([StringComparer]::Ordinal)
    $definersByName = [System.Collections.Generic.Dictionary[string, object]]::new([StringComparer]::Ordinal)
    foreach ($moduleKey in $allModuleKeys) {
        $moduleIndex = Get-ModuleDefinitionIndex ([string]$moduleTexts[$moduleKey])
        $moduleDefinitions[$moduleKey] = $moduleIndex
        # Through PSBase: a module that defines a function named Keys would otherwise answer for the key collection (r12 pass 1 A2).
        foreach ($definedName in @($moduleIndex.PSBase.Keys)) {
            if ($moduleIndex[$definedName].end -lt 0) { continue }
            if (-not $definersByName.ContainsKey($definedName)) { $definersByName[$definedName] = [System.Collections.Generic.List[string]]::new() }
            $definersByName[$definedName].Add($moduleKey)
        }
    }
    foreach ($spliceSource in $SpliceSource) {
        foreach ($site in @(Get-SpliceCallSites $spliceSource)) {
            # Bind the call to the module(s) the extractor will really read, so a same-named helper in another
            # module is never scanned in its place. A call whose binding cannot be proven is a finding.
            $candidates = $allModuleKeys
            $bindingFailure = ''
            switch ($site.bind.kind) {
                'unsupported' { $bindingFailure = $site.bind.reason }
                'default' {
                    if ($extractorModules.Count -eq 1) { $candidates = @($extractorModules) }
                    elseif ($extractorModules.Count -gt 1) { $bindingFailure = 'more than one -ModulePath module defines the extractor, so the default module is ambiguous' }
                }
                'path' {
                    # By FULL path: a same-named file in another directory is a different module.
                    # r10 (sol r9 pass 10 A1, A8): by the file the path opens (Get-PhysicalPath), so another spelling of a supplied module
                    # binds it, and a spelling no file answers to (a.psm1 beside only A.psm1 in a case-sensitive directory) binds nothing.
                    $physical = Get-PhysicalPath ([string]$site.bind.path)
                    # r19 (sol r17 pass 2 A2 sibling): the spelling must open this same file at the end of the scan.
                    Register-CallPathBinding ([string]$site.bind.path) $physical
                    $candidates = @(if ($null -ne $physical) { Select-ModuleKeysByFullPath $allModuleKeys $moduleFullPaths $physical })
                    if ($candidates.Count -gt 1) { $bindingFailure = "-ModulePath names '$($site.bind.path)', which matches more than one scanner -ModulePath module ($($candidates -join ', ')) when case is ignored, so the file it reads is ambiguous" }
                    elseif ($candidates.Count -ne 1) { $bindingFailure = "-ModulePath names '$($site.bind.path)', which is not a scanner -ModulePath module" }
                }
            }
            # <Module>\Get-AttrCudaEmbeddedFunctionSource runs THAT module's extractor. Only the real extractor module
            # (AttrCudaArtifacts) or the one module this call was bound to is the extractor this scan reads; any other
            # qualifier may run an extractor, and read a module, the scan never saw.
            # r10: read even when the binding already failed, so the reason names the qualifier too.
            if ($site.qualifier -and $site.qualifier -ine 'AttrCudaArtifacts' -and
                -not ($candidates.Count -eq 1 -and [IO.Path]::GetFileNameWithoutExtension($candidates[0]) -ieq $site.qualifier)) {
                $qualified = "the call is module-qualified by '$($site.qualifier)', which is not the module this scan binds"
                $bindingFailure = if ($bindingFailure) { "$qualified; $bindingFailure" } else { $qualified }
            }
            if ($bindingFailure) {
                Add-SpliceFinding $site.source $site.line '' $site.text "the extractor module this call reads cannot be bound: $bindingFailure" 'unproven-binding'
                continue
            }
            foreach ($functionName in $site.names) {
                # The extractor's own pattern (Get-AttrCudaEmbeddedFunctionSource in AttrCudaArtifacts.psm1) is answered from the
                # definer index (Get-ModuleDefinitionIndex). r16: a name that is not plain (empty, or with whitespace or '{') is not
                # indexed, and the call is refused (fail closed): the pattern could match a header filed under another name.
                if (-not [regex]::IsMatch([string]$functionName, '\A[^\s{]+\z')) {
                    Add-SpliceFinding $site.source $site.line '' $site.text "the call names '$functionName', which is not a plain function name (it is empty or holds whitespace or '{'), so the function the extractor's pattern matches for it is unproven" 'unproven-binding'
                    continue
                }
                $setKey = if ([object]::ReferenceEquals($candidates, $allModuleKeys)) { '*' } else { $candidates -join "`0" }
                $definers = $null
                if (-not $definersMemo.TryGetValue("$setKey`0`0$functionName", [ref]$definers)) {
                    $named = $null
                    if (-not $definersByName.TryGetValue($functionName, [ref]$named)) { $named = @() }
                    $script:scanCost.moduleNameWork++
                    if ($setKey -eq '*') {
                        $script:scanCost.moduleNameWork += $named.Count
                        $definers = [string[]]@($named)
                    } else {
                        # A bound candidate set (one path or the default module) is read member by member in that module's own index,
                        # never by filtering every module that defines the name. r16 (sol r16 pass 1 A1): n literal paths to n modules
                        # that all define Probe were n one-module sets that each filtered all n definers (n x n); each now costs its
                        # own size (one). The set keeps the module order, as the old filter of the candidates did.
                        $definers = [string[]]@($candidates | Where-Object {
                            $script:scanCost.moduleNameWork++
                            $memberDefinition = $null
                            $moduleDefinitions[$_].TryGetValue([string]$functionName, [ref]$memberDefinition) -and $memberDefinition.end -ge 0 })
                    }
                    $definersMemo["$setKey`0`0$functionName"] = $definers
                }
                if ($definers.Count -eq 0) {
                    $where = if ($site.bind.kind -eq 'path' -or ($site.bind.kind -eq 'default' -and $extractorModules.Count -eq 1)) { "the module this call reads ($($candidates[0]))" } else { 'no -ModulePath module' }
                    Add-SpliceFinding $site.source $site.line $functionName $site.text "$where defines an extractable function named '$functionName'"
                    continue
                }
                if ($definers.Count -gt 1) {
                    Add-SpliceFinding $site.source $site.line $functionName $site.text "'$functionName' is defined by more than one candidate module ($($definers -join ', ')) and the call does not bind it to one" 'unproven-binding'
                    continue
                }
                $module = $definers[0]
                $key = "$module::$functionName"
                if (-not $entries.Contains($key)) {
                    # r16: the body and line from the module's index (no second search, no count of the line breaks before the body).
                    $definition = Find-ModuleDefinition $moduleDefinitions[$module] ([string]$moduleTexts[$module]) $functionName
                    $entries[$key] = [ordered]@{ module = $module; name = $functionName; line = $definition.line; body = $definition.body
                                                 callers = [System.Collections.Generic.List[string]]::new()
                                                 # r16 (sol r15 pass 4 A7, pass 3 A5): the callers as a set too, so n distinct callers of
                                                 # one entry cost n checks, not the n(n-1)/2 comparisons of a list search.
                                                 callerSet = [System.Collections.Generic.HashSet[string]]::new([StringComparer]::Ordinal) }
                }
                $script:scanCost.spliceLookupWork++
                if ($entries[$key].callerSet.Add([string]$site.source)) { $entries[$key].callers.Add($site.source) }
            }
        }
    }
    foreach ($entry in $entries.PSBase.Values) {
        $bytes = [Text.Encoding]::UTF8.GetBytes([string]$entry.body)
        $sha = [BitConverter]::ToString([Security.Cryptography.SHA256]::Create().ComputeHash($bytes)).Replace('-', '').ToLowerInvariant()
        $spliced.Add([ordered]@{ module = $entry.module; name = $entry.name; line = $entry.line; bodyLength = $bytes.Length; bodySha256 = $sha; callers = @($entry.callers) })
        $before = $violations.Count
        $script:bodyMode = $true
        # r2 pass 4 A8: a body extracted from a .ps1 helper is parsed under that .ps1 name, as its module pass is (S2 holds in both).
        # r12 (sol r11 pass 14 A4): by the module's PHYSICAL path, the name its module pass parsed it under, not the -ModulePath label: a
        # .psm1 link to a .ps1 is that .ps1 in both phases, so one body never gets two S2 verdicts.
        $bodyFile = [string]$moduleFullPaths[$entry.module]
        if ([IO.Path]::GetExtension($bodyFile) -ine '.ps1') { $bodyFile = '' }
        try { Invoke-Scan "$($entry.module)::$($entry.name)" ([string]$entry.body) $moduleFunctions -FunctionBody -FileName $bodyFile } finally { $script:bodyMode = $false }
        foreach ($finding in @($violations.GetRange($before, $violations.Count - $before))) {
            $token = if ($finding.Contains('token')) { $finding.token } else { [string]$finding.rule }
            $absolute = if ($finding.line -ge 1) { $entry.line + $finding.line - 1 } else { $entry.line }
            $origin = if ($finding.Contains('origin')) { [string]$finding.origin } else { '' }
            $splicedViolations.Add([ordered]@{ source = $finding.source; module = $entry.module; function = $entry.name; line = $absolute; rule = $finding.rule; token = $token; origin = $origin; text = $finding.text; reason = $finding.reason })
        }
        $violations.RemoveRange($before, $violations.Count - $before)
    }
}

# r19 (sol r17 pass 2 A2): every input still holds the bytes the scan read, and every call's -ModulePath spelling still opens the file
# it was bound to, or the run ends nonzero with no verdict.
Assert-ScanInputsUnchanged
Assert-ModuleBytesUnchanged $modulePhysicalPaths
$verdict = [ordered]@{ templates = @($scanned); violations = @($violations); spliced = @($spliced); splicedViolations = @($splicedViolations) }
if ($CostCounters) { $verdict.costCounters = $script:scanCost }
$verdict | ConvertTo-Json -Depth 6
} finally {
    # r20 (adversary pass 2 A2): with or without a verdict (the try opens before the module reads).
    Close-ScannedInputs
}
