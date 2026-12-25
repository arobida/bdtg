#!/usr/bin/env python3
"""Compare bdtg with ast-grep on real code: parity.py BDTG CORPUS

CORPUS holds shallow clones of microsoft/vscode, django/django and tokio-rs/tokio.
Findings are compared as sets, because ast-grep's order across files and rules is random.
"""
import json, os, subprocess, sys
from concurrent.futures import ThreadPoolExecutor
BIN, C = os.path.abspath(sys.argv[1]), os.path.abspath(sys.argv[2]) + '/'
TS=C+'vscode/src/vs/base/common'; PY=C+'django/django/db'; RS=C+'tokio/tokio/src'
def run(b,a,cwd):
    r=subprocess.run([b,'scan']+a,cwd=cwd,capture_output=True,text=True); return r
def canon(s,js):
    if js:
        try: v=json.loads(s) if js!='stream' else [json.loads(l) for l in s.splitlines()]
        except Exception as e: return ['BAD '+s[:300]]
        for x in v:
            if 'labels' in x and x['labels']: x['labels'].sort(key=lambda l:json.dumps(l,sort_keys=True))
            if 'metaVariables' in x and x['metaVariables'] is None: del x['metaVariables']
        return sorted(json.dumps(x,sort_keys=True) for x in v)
    return sorted(s.split('\n'))
def cmp(a,cwd,js=None,quiet=False):
    x=run('ast-grep',a,cwd); y=run(BIN,a,cwd)
    cx,cy=canon(x.stdout,js),canon(y.stdout,js)
    ok=cx==cy and x.returncode==y.returncode
    if not ok and not quiet:
        print('DIFF',' '.join(a)[:110].replace('\n','|'),'rc',x.returncode,y.returncode,'n',len(cx),len(cy))
        d=[l for l in cx if l not in cy][:1]; e=[l for l in cy if l not in cx][:1]
        d=(d or [''])[0]; e=(e or [''])[0]; i=0
        while i<min(len(d),len(e)) and d[i]==e[i]: i+=1
        print('  -',d[max(0,i-60):i+140]); print('  +',e[max(0,i-60):i+140])
        if y.stderr!=x.stderr: print('  err-',x.stderr[:260].replace('\n','|')); print('  err+',y.stderr[:260].replace('\n','|'))
    return ok
R=[]
def r(lang,d,body): R.append((lang,d,'id: t\nlanguage: '+lang+'\nmessage: "m $A"\n'+body))
r('ts',TS,'rule: {pattern: "$A.$B($$$C)"}')
r('ts',TS,'rule: {pattern: "$A = $B", inside: {kind: method_definition, stopBy: end}}')
r('ts',TS,'rule: {kind: call_expression, has: {field: function, pattern: "$A.push"}}')
r('ts',TS,'rule: {kind: call_expression, has: {kind: string, stopBy: end}}')
r('ts',TS,'rule: {kind: if_statement, not: {has: {field: alternative, kind: else_clause}}}')
r('ts',TS,'rule: {kind: return_statement, follows: {kind: expression_statement}}')
r('ts',TS,'rule: {kind: expression_statement, precedes: {kind: return_statement, stopBy: end}}')
r('ts',TS,'rule: {kind: expression_statement, follows: {kind: lexical_declaration, stopBy: {kind: if_statement}}}')
r('ts',TS,'rule: {any: [{pattern: "$A === undefined"}, {pattern: "$A === null"}]}')
r('ts',TS,'rule: {all: [{kind: identifier}, {regex: "^[A-Z]\\\\w+Error$"}]}')
r('ts',TS,'rule: {pattern: "$A($B)"}\nconstraints: {A: {kind: identifier}, B: {regex: "^this"}}')
r('ts',TS,'rule: {kind: identifier, nthChild: 2, inside: {kind: arguments}}')
r('ts',TS,'rule: {nthChild: {position: "2n+1", reverse: true, ofRule: {kind: number}}, kind: number}')
r('ts',TS,'rule: {kind: "call_expression > member_expression"}')
r('ts',TS,'rule: {kind: "class_body method_definition:has(return_statement)"}')
r('ts',TS,'rule: {kind: "statement_block > :is(if_statement, for_statement):not(:has(return_statement))"}')
r('ts',TS,'rule: {kind: "return_statement:nth-child(2)"}')
r('ts',TS,'rule: {pattern: {context: "class A { $X: $T }", selector: public_field_definition}}')
r('ts',TS,'rule: {pattern: {context: "$A($$$B)", strictness: signature}, inside: {kind: arguments}}')
r('ts',TS,'utils: {isfn: {any: [{kind: function_declaration}, {kind: arrow_function}]}, deep: {inside: {matches: isfn, stopBy: end}}}\nrule: {kind: throw_statement, matches: deep}')
r('ts',TS,'rule: {pattern: "$A + $B", has: {pattern: $A, stopBy: end}}')
r('ts',TS,'rule: {pattern: "$F($A)", inside: {pattern: "$F($$$)", stopBy: end}}')
r('ts',TS,'rule: {kind: identifier, inside: {field: name, kind: function_declaration}}')
r('ts',TS,'rule: {kind: number, inside: {kind: call_expression, stopBy: {kind: statement_block}}}')
r('ts',TS,'rule: {kind: function_declaration, has: {field: body, stopBy: {kind: if_statement}, kind: return_statement}}')
r('ts',TS,'rule: {pattern: "$A.$B($$$C)"}\ntransform: {N: {convert: {source: $B, toCase: snakeCase}}, M: {substring: {source: $N, startChar: 1, endChar: -1}}, Z: {replace: {source: $A, replace: "(\\\\w)(\\\\w)", by: "$2$1"}}}\nfix: "$N($Z, $M, $$$C)"')
r('ts',TS,'rule: {pattern: "$A.$B($$$C)"}\ntransform: {N: "convert($B, toCase=kebabCase, separatedBy=[caseChange])", M: "substring($N, startChar=-3)"}\nfix: "$N $M"')
r('ts',TS,'rule: {pattern: "if ($A) { $$$B }"}\nfix: |-\n  when($A, () => {\n      $$$B\n  })')
r('ts',TS,'rule: {pattern: "return [$$$L]"}\nrewriters: [{id: num, rule: {pattern: $N, kind: identifier}, fix: "<$N>"}]\ntransform: {R: {rewrite: {source: $$$L, rewriters: [num], joinBy: " | "}}, S: {rewrite: {source: $$$L, rewriters: [num]}}}\nfix: "return $R / $S"')
r('ts',TS,'rule: {kind: identifier, inside: {kind: arguments}}\nfix: {template: "", expandEnd: {regex: ","}}')
r('ts',TS,'rule: {kind: identifier, inside: {kind: arguments}}\nfix: {template: "X", expandStart: {regex: ",", stopBy: end}}')
r('python',PY,'rule: {pattern: "def $F($$$A): $$$B", has: {pattern: "return $R", stopBy: end}}')
r('python',PY,'rule: {pattern: "self.$A($$$B)", not: {inside: {kind: if_statement, stopBy: end}}}')
r('python',PY,'rule: {kind: decorated_definition, has: {field: definition, kind: function_definition, has: {field: name, regex: "^get_"}}}')
r('python',PY,'rule: {pattern: "if $A:\\n  $$$B"}\nfix: "while $A:\\n  $$$B"')
r('python',PY,'rule: {pattern: "$A = $B"}\nlabels: {A: {style: primary, message: target}}')
r('rust',RS,'rule: {pattern: "$A.unwrap()", inside: {kind: function_item, stopBy: end, has: {field: name, regex: test}}}')
r('rust',RS,'rule: {kind: macro_invocation, has: {field: macro, regex: "^(assert|panic)"}}')
r('rust',RS,'rule: {pattern: "fn $A($$$P) -> $R { $$$B }"}\nfix: "fn $A($$$P) -> Result<$R> { $$$B }"')
r('rust',RS,'rule: {range: {start: {line: 10, column: 0}, end: {line: 10, column: 14}}, kind: use_declaration}')
PATTERNS=[('ts',TS,'$A.$B($$$C)'),('ts',TS,'if ($A) { $$$B }'),('ts',TS,'const $A = $B'),('python',PY,'def $F($$$A): $$$B'),('python',PY,'self.$X = $Y'),('rust',RS,'$A.unwrap()'),('rust',RS,'fn $F($$$A) { $$$B }'),('js',C+'django','$A($$$)'),('css',C+'django','color: $A')]
def rule(x): return cmp(['--inline-rules',x[2],'--json=compact','-j2',x[1]],C,1)
def pattern(x):
    a=[sorted(subprocess.run([b,'run','-p',x[2],'-l',x[0],'-j2','-C1','--heading','always',x[1]],capture_output=True,text=True).stdout.split('\n')) for b in ('ast-grep',BIN)]
    if a[0]!=a[1]: print('DIFF',x)
    return a[0]==a[1]
with ThreadPoolExecutor(4) as p: r=list(p.map(rule,R))+list(p.map(pattern,PATTERNS))
print(len(r),'checks,',r.count(False),'differ'); sys.exit(not all(r))
