import {expect,test} from 'bun:test';
import {evaluatedByNode,proposedAfterRounds} from './eval-rounds';

/* A sloppy direct eval's var declaration (EvalDeclarationInstantiation,
 * ES2026 19.2.1.3) is created in the caller's variable environment: its
 * function's, or the global one. Step 3 rejects it with a SyntaxError only
 * when a lexical declaration of the name lies between the eval's lexical
 * environment and that variable environment (or, for a global variable
 * environment, is a global lexical declaration). A let, const or class of
 * the name outside the caller's function does not conflict: the new var
 * shadows it in that function from then on. Each program here reads the
 * name after such an eval; the analysis must cover what Node evaluates. */

const SCOPES:readonly {name:string;declare:(body:string)=>string}[]=[
 {name:'outer script const',declare:body=>`const owner = first;\n${body}`},
 {name:'outer script let',declare:body=>`let owner = first;\n${body}`},
 {name:'outer script class',declare:body=>`class owner { static a = "fa;"; }\n${body}`},
 {name:'outer script var',declare:body=>`var owner = first;\n${body}`},
 {name:'undeclared',declare:body=>body},
 {name:'enclosing function const',declare:body=>`function outer() { const owner = first;\n${body} }\nouter();`},
 {name:'enclosing block const',declare:body=>`{ const owner = first;\n${body} }`},
];
const READS:readonly {name:string;body:string}[]=[
 {name:'read after the eval',body:'function rebind() { eval("var owner = second"); var s = owner.a; eval(s); }\nrebind();'},
 {name:'closure reads after the eval',body:'function rebind() { eval("var owner = second"); return () => owner.a; }\nvar s = rebind()(); eval(s);'},
 {name:'arrow function caller',body:'const rebind = () => { eval("var owner = second"); var s = owner.a; eval(s); };\nrebind();'},
 {name:'write before the eval reaches the outer binding',body:'function rebind() { try { owner = second; } catch {} eval("var owner = first"); }\nrebind(); var s = typeof owner === "object" ? owner.a : "u;"; eval(s);'},
];

test('a direct eval var shadows a lexical declaration outside its function',async()=>{
 const prelude='const first = {a: "fa;"}, second = {a: "sa;"};\n';
 const cases=SCOPES.flatMap(scope=>READS.map(read=>({scope:scope.name,read:read.name,source:prelude+scope.declare(read.body)})));
 const actual=evaluatedByNode(cases.map(entry=>entry.source));
 const results=[];
 for(const [index,entry] of cases.entries()){
  const choices=await proposedAfterRounds(entry.source);
  results.push({scope:entry.scope,read:entry.read,covered:choices===null||actual[index]!.every(value=>!!choices?.includes(value))});
 }
 expect(results).toEqual(cases.map(entry=>({scope:entry.scope,read:entry.read,covered:true})));
});

test('a lexical declaration in the caller\'s own var scope still rejects the eval var',async()=>{
 const sources=[
  'function f() { let x = "a;"; eval("var x = 1"); }\ntry { f(); } catch (e) { var s = e instanceof SyntaxError ? "y;" : "n;"; eval(s); }',
  'function f() { { const x = 1; eval("var x = 2"); } }\ntry { f(); } catch (e) { var s = e instanceof SyntaxError ? "y;" : "n;"; eval(s); }',
  'let x = 1;\ntry { eval("var x = 2"); } catch (e) { var s = e instanceof SyntaxError ? "y;" : "n;"; eval(s); }',
 ];
 const actual=evaluatedByNode(sources);
 expect(actual).toEqual([['y;'],['y;'],['y;']]);
 const results=[];
 for(const source of sources){const choices=await proposedAfterRounds(source);results.push(choices===null||!!choices?.includes('y;'));}
 expect(results).toEqual([true,true,true]);
});

test('a read nested deep inside the eval\'s function resolves to its var',async()=>{
 const depth=300,source=`function f() { eval("var y = 'e;'"); return ${'() => '.repeat(depth)}y; }\nvar s = f()${'()'.repeat(depth)}; eval(s);`;
 expect(evaluatedByNode([source])).toEqual([['e;']]);
 const started=performance.now();
 expect(await proposedAfterRounds(source)).toEqual(['e;']);
 expect(performance.now()-started).toBeLessThan(20_000);
});
