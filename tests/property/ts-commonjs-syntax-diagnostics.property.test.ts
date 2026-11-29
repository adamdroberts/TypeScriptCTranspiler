import {expect,test} from 'bun:test';
import * as fs from 'node:fs/promises';
import * as os from 'node:os';
import * as path from 'node:path';
import {compile} from '../../src/compile';

/* TypeScript's CommonJS module syntax under this compiler's module esnext
 * (TypeScript 7's default): `export =` is TS1203 and `import x = require()`
 * TS1202, TypeScript's own diagnostics, in a .cts file and in a .ts module
 * alike; `export =` in a Script-goal .cts file is reported, not a checker
 * crash. */

const partitions:{file:string;source:string;code:string}[]=[
 {file:'assign.cts',source:'class Counter { n = 1; }\nexport = Counter;\n',code:'TS1203'},
 {file:'assign.ts',source:'class Counter { n = 1; }\nexport = Counter;\n',code:'TS1203'},
 {file:'require.cts',source:'import helpers = require("./helpers.cjs");\nconsole.log(helpers);\n',code:'TS1202'},
];

test('CommonJS module syntax reports TypeScript diagnostics',async()=>{
 const temporary=await fs.mkdtemp(path.join(os.tmpdir(),'tsc2c-ts-commonjs-syntax-'));
 try{
  await fs.writeFile(path.join(temporary,'helpers.cjs'),'exports.x = 1;\n');
  for(const {file,source,code} of partitions){
   const entry=path.join(temporary,file),diagnostics:string[]=[];
   await fs.writeFile(entry,source);
   const result=await compile({entry,output:path.join(temporary,file+'.out'),buildDir:path.join(temporary,file+'-build'),diagnosticWriter:message=>diagnostics.push(message)});
   expect({file,exitCode:result.exitCode,reported:diagnostics.join('').includes(code)}).toEqual({file,exitCode:2,reported:true});
  }
 }finally{await fs.rm(temporary,{recursive:true,force:true});}
},120_000);
