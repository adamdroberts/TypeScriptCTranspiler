import {expect,test} from 'bun:test';
import {finiteEvalScriptSourceGraph} from '../test262/native-host';

/* An eval whose source the analysis has proven but not yet generated (no
 * evaluation entry yet: a discovery solve) has a pending completion, normal
 * or abrupt (PerformEval, ES2026 19.2.1.1: ParseScript may fail with a
 * SyntaxError, and the code may throw). A handler around the call must see
 * a pending exception, so what its catch block stores is not sealed as
 * never happening and the sources it selects are still discovered. Each
 * program's last eval selects a source by what the catch block observed;
 * the discovery loop (the one the compiler and the Test262 host run) must
 * reach the source that evaluation itself selects. */

function discovered(program:string):readonly string[]{
 const graph=finiteEvalScriptSourceGraph([{path:'/virtual/pending-eval/main.js',source:program,goal:'script'}],[],'test262');
 expect(graph.error).toBeNull();
 return graph.directEvalSources.map(source=>source.source);
}

const sources=['"a b c"','"let = ;"','"throw 1;"','"1;"'];
const calls=[(s:string)=>`(0, eval)(${s})`,(s:string)=>`eval(${s})`];
const observers=['e instanceof SyntaxError','true','e === 1'];

test('a handler around an ungenerated eval source reaches what evaluation selects',()=>{
 for(const source of sources)for(const call of calls)for(const observer of observers){
  const program=`var ok = false;\ntry { ${call(source)}; } catch (e) { ok = ${observer}; }\neval(ok ? "T;" : "F;");\n`;
  let ok=false;try{(0,eval)(JSON.parse(source));}catch(e){ok=(0,eval)(`(function(e){return ${observer};})`)(e);}
  const expected=ok?'T;':'F;';
  expect({program,reached:discovered(program).includes(expected)}).toEqual({program,reached:true});
 }
},900_000);

// A chain of handlers, each guarding the next eval: each catch block runs,
// so evaluation reaches the final "T;", and discovery must reach it too.
test('a deep chain of guarded handlers stays sound',()=>{
 const depth=120;let program='var ok = true;\n';
 for(let index=0;index<depth;index++)program+=`if (ok) { try { (0, eval)("x${index} y"); ok = false; } catch (e) { ok = e instanceof SyntaxError; } }\n`;
 program+='eval(ok ? "T;" : "F;");\n';
 expect(discovered(program)).toContain('T;');
},900_000);
