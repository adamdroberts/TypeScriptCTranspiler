import * as fs from "node:fs";
import * as path from "node:path";
import {resolvePackageRoot} from "./program";

export const runtimeCollectionMethods:ReadonlyMap<string,{operation:string;name:string;length:number;mapOnly:boolean}>=new Map(
    [...fs.readFileSync(path.join(resolvePackageRoot(),"runtime/tsc_collection_methods.def"),"utf8")
        .matchAll(/^TSC_COLLECTION_METHOD\((\w+), (\w+), (\d+), (true|false)\)$/gm)]
        .map(([,operation,name,length,mapOnly])=>[operation!,{operation:operation!,name:name!,length:Number(length),mapOnly:mapOnly==="true"}] as const),
);
if(!runtimeCollectionMethods.size)throw new Error("missing native collection method descriptors");

export const runtimeSetCompositionMethods:ReadonlyMap<string,string>=new Map(
    [...fs.readFileSync(path.join(resolvePackageRoot(),"runtime/tsc_collection_methods.def"),"utf8")
        .matchAll(/^TSC_SET_COMPOSITION\((\w+), (\w+)\)$/gm)].map(([,operation,name])=>[name!,operation!] as const),
);

/** Filesystem operation identity is one collection across direct and imported receivers. */
export const runtimeFsExports: ReadonlyMap<"sync" | "promises", ReadonlySet<string>> = (() => {
    const channels = new Map<"sync" | "promises", Set<string>>([["sync", new Set()], ["promises", new Set()]]);
    const definition = fs.readFileSync(path.join(resolvePackageRoot(), "runtime/tsc_fs_operations.def"), "utf8");
    for (const line of definition.split(/\r?\n/)) {
        if (!line.startsWith("TSC_FS_EXPORT")) continue;
        const match = /^TSC_FS_EXPORT\((SYNC|PROMISES), (\w+), (\d+)\)$/.exec(line);
        if (!match) throw new Error("filesystem operation collection cannot be represented");
        const channel = channels.get(match[1] === "SYNC" ? "sync" : "promises")!;
        if (channel.has(match[2]!)) throw new Error("filesystem operation collection cannot be represented");
        channel.add(match[2]!);
    }
    if ([...channels.values()].some(channel => channel.size === 0)) throw new Error("filesystem operation collection cannot be represented");
    return channels;
})();

export const runtimeFsConstants: ReadonlySet<string> = new Set(
    [...fs.readFileSync(path.join(resolvePackageRoot(), "runtime/tsc_fs_operations.def"), "utf8")
        .matchAll(/^TSC_FS_CONSTANT\((\w+), [^)]+\)$/gm)].map(match => match[1]!),
);
if (!runtimeFsConstants.size) throw new Error("filesystem operation collection cannot be represented");

/** Host import publication uses the same collection as the native module. */
export const runtimeUtilExports: ReadonlySet<string> = new Set(
    [...fs.readFileSync(path.join(resolvePackageRoot(), "runtime/tsc_util_exports.def"), "utf8")
        .matchAll(/^TSC_UTIL_EXPORT\((\w+), \w+\)$/gm)].map(match => match[1]!),
);
if (!runtimeUtilExports.size) throw new Error("missing native util export collection");

export const runtimeFsFdOperations: ReadonlyMap<string,number> = new Map(
    [...fs.readFileSync(path.join(resolvePackageRoot(), "runtime/tsc_fs_operations.def"), "utf8")
        .matchAll(/^TSC_FS_FD_OPERATION\((\w+), /gm)].map((match,index) => [match[1]!,index]),
);
if (!runtimeFsFdOperations.size) throw new Error("missing native filesystem descriptor collection");

const pathPosixDescriptors=fs.readFileSync(path.join(resolvePackageRoot(),"runtime/tsc_runtime.h"),"utf8")
    .match(/#define TSC_PATH_POSIX_OPERATIONS\(X\) ([\s\S]*?)\ntsc_str_t\* tsc_path_posix_values/)?.[1];
export const runtimePathPosixOperations:ReadonlyMap<string,number>=new Map(
    [...(pathPosixDescriptors??"").matchAll(/X\(\w+, (\w+), -?\d+\)/g)].map((match,index)=>[match[1]!,index]),
);
if(!runtimePathPosixOperations.size)throw new Error("missing native POSIX path operation collection");

/** Names/attributes are projected from the native Realm initializer's table.
 * Ambient declarations describe types, not the current value of a binding. */
export interface RuntimeGlobalBinding {
    kind: "intrinsic" | "function" | "value";
    /** Function kind only: the native `length` own property. */
    length?: number;
    writable: boolean;
    configurable: boolean;
    enumerable: boolean;
    /** Normal call result only; abrupt conversion outcomes remain separate. */
    normalResult?: "non-string" | "boolean" | "object" | "unknown" | "not-callable" | "primitive-string";
}

/** Source owners project the same descriptor collection installed natively. */
export const runtimeMathMethods:ReadonlyMap<string,{length:number;kind:string}>=new Map(
    fs.readFileSync(path.join(resolvePackageRoot(),"runtime/tsc_math_methods.def"),"utf8")
        .split(/\r?\n/).filter(line=>line.startsWith('TSC_MATH_')).map(line=>{
            const row=/^TSC_MATH_(UNARY|BINARY|VARIADIC)\((\w+), ([^\n]+)\)$/.exec(line);
            if(!row)throw new Error("invalid native Math method descriptor");
            const [,form,name,arguments_]=row,parts=arguments_!.split(',').map(value=>value.trim());
            const length=form==='UNARY'?1:form==='BINARY'?2:Number(parts[0]),kind=form==='VARIADIC'?parts[1]?.replace('TSC_MATH_',''):form;
            if(!Number.isInteger(length)||length<0||!['UNARY','BINARY','RANDOM','MIN','MAX','HYPOT','SUM_PRECISE'].includes(kind??''))throw new Error("invalid native Math method descriptor");
            return [name!,{length,kind:kind!}] as const;
        }),
);
if(!runtimeMathMethods.size)throw new Error("missing native Math method descriptors");

/** Element brands and widths share the native TypedArray collection. */
export const runtimeTypedArrayDescriptors:ReadonlyMap<string,{width:number;kind:string}>=new Map(
    fs.readFileSync(path.join(resolvePackageRoot(),"runtime/tsc_typed_array.def"),"utf8")
        .split(/\r?\n/).filter(line=>line.startsWith("TSC_TYPED_ARRAY")).map(line=>{
            const row=/^TSC_TYPED_ARRAY\((\w+), (\d+), (SIGNED|UNSIGNED|CLAMPED|FLOAT|BIG_SIGNED|BIG_UNSIGNED)\)$/.exec(line);
            if(!row||!Number.isSafeInteger(Number(row[2]))||Number(row[2])<=0)throw new Error("invalid native TypedArray descriptor");
            return [row[1]!,{width:Number(row[2]),kind:row[3]!}] as const;
        }),
);
if(!runtimeTypedArrayDescriptors.size)throw new Error("missing native TypedArray descriptors");

/** The accessor properties of the native-prototype builtins' intrinsic
 * prototypes, from the collections the runtime installs (tsc_array_buffer.c
 * and tsc_dataview.c include the same rows): ArrayBuffer and
 * SharedArrayBuffer's getters by owner mask, DataView's getters. Each getter
 * checks its receiver's internal slots and throws a TypeError otherwise
 * (ES2026 25.1.6.1, 25.2.5.1, 25.3.4.1). */
export const runtimeNativePrototypeAccessors:ReadonlyMap<string,ReadonlySet<string>>=(()=>{
    const accessors=new Map<string,Set<string>>([["ArrayBuffer",new Set()],["SharedArrayBuffer",new Set()],["DataView",new Set()]]);
    for(const line of fs.readFileSync(path.join(resolvePackageRoot(),"runtime/tsc_array_buffer.def"),"utf8").split(/\r?\n/)){
        if(!line.startsWith("TSC_ARRAY_BUFFER_MEMBER"))continue;
        const row=/^TSC_ARRAY_BUFFER_MEMBER\((\w+), (\w+), (true|false), (true|false), (\d+), ([123])\)$/.exec(line);
        if(!row)throw new Error("invalid native ArrayBuffer member descriptor");
        if(row[3]!=="true"||row[4]!=="false")continue;
        if(Number(row[6])&1)accessors.get("ArrayBuffer")!.add(row[1]!);
        if(Number(row[6])&2)accessors.get("SharedArrayBuffer")!.add(row[1]!);
    }
    for(const line of fs.readFileSync(path.join(resolvePackageRoot(),"runtime/tsc_dataview.def"),"utf8").split(/\r?\n/)){
        if(!line.startsWith("TSC_DATAVIEW_GETTER"))continue;
        const row=/^TSC_DATAVIEW_GETTER\((\w+), (\w+)\)$/.exec(line);
        if(!row)throw new Error("invalid native DataView getter descriptor");
        accessors.get("DataView")!.add(row[1]!);
    }
    for(const [name,names] of accessors)if(!names.size)throw new Error(`missing native ${name} accessor descriptors`);
    return accessors;
})();

/** %TypedArray%.prototype's traversal methods: the collection the runtime
 * installs (tsc_typed_array.c includes the same rows). */
export const runtimeTypedArrayPrototypeMethods:ReadonlyMap<string,{length:number}>=new Map(
    fs.readFileSync(path.join(resolvePackageRoot(),"runtime/tsc_typed_array_methods.def"),"utf8")
        .split(/\r?\n/).filter(line=>line.trim()).map(line=>{
            const row=/^TSC_TYPED_METHOD\((\w+), (\w+), (true|false), (\d+)\)$/.exec(line);
            if(!row)throw new Error("invalid native TypedArray method descriptor");
            return [row[1]!,{length:Number(row[4])}] as const;
        }),
);
if(!runtimeTypedArrayPrototypeMethods.size)throw new Error("missing native TypedArray method descriptors");

/** Atomics callable identities share the native operation collection. */
export const runtimeAtomicsMethods:ReadonlyMap<string,{operation:string;length:number}>=new Map(
    fs.readFileSync(path.join(resolvePackageRoot(),"runtime/tsc_atomics.def"),"utf8")
        .split(/\r?\n/).filter(line=>line.startsWith("TSC_ATOMICS_MEMBER")).map(line=>{
            const row=/^TSC_ATOMICS_MEMBER\((\w+), (\w+), (\d+)\)$/.exec(line);
            if(!row)throw new Error("invalid native Atomics method descriptor");
            return [row[1]!,{operation:row[2]!,length:Number(row[3])}] as const;
        }),
);
if(!runtimeAtomicsMethods.size)throw new Error("missing native Atomics method descriptors");

/** Timer globals, imports and source owners share native argument metadata. */
export const runtimeCallbackTimerDescriptors:ReadonlyMap<string,{operation:string;length:number;action:string;queue:string;delay:number;actuals:number;moduleExport:boolean}>=new Map(
    fs.readFileSync(path.join(resolvePackageRoot(),"runtime/tsc_callback_timers.def"),"utf8")
        .split(/\r?\n/).filter(line=>line.startsWith("TSC_CALLBACK_TIMER_OPERATION")).map(line=>{
            const row=/^TSC_CALLBACK_TIMER_OPERATION\((\w+), (\w+), (\d+), (SCHEDULE|REPEAT|CLEAR), (DELAYED|IMMEDIATE|MICROTASK), (-?\d+), (-?\d+), (true|false)\)$/.exec(line);
            if(!row)throw new Error("invalid native callback timer descriptor");
            return [row[1]!,{operation:row[2]!,length:Number(row[3]),action:row[4]!,queue:row[5]!,delay:Number(row[6]),actuals:Number(row[7]),moduleExport:row[8]==="true"}] as const;
        }),
);
if(!runtimeCallbackTimerDescriptors.size)throw new Error("missing native callback timer descriptors");

export const runtimeObjectPrototypeDescriptors:ReadonlyMap<string,{length:number;normalResult:NonNullable<RuntimeGlobalBinding["normalResult"]>}>=new Map(
    fs.readFileSync(path.join(resolvePackageRoot(),"runtime/tsc_object_prototype_methods.def"),"utf8")
        .split(/\r?\n/).filter(line=>line.startsWith("TSC_OBJECT_PROTOTYPE_METHOD")).map(line=>{
            const row=/^TSC_OBJECT_PROTOTYPE_METHOD\((\w+), ([\d.]+), [^,]+, .*?, (BOOLEAN|OBJECT|UNKNOWN|NON_STRING)\)$/.exec(line);
            if(!row)throw new Error("invalid canonical Object.prototype method descriptor");
            return [row[1]!,{length:Number(row[2]),normalResult:row[3]!.toLowerCase().replaceAll("_","-") as NonNullable<RuntimeGlobalBinding["normalResult"]>}] as const;
        }),
);
export const runtimeObjectPrototypeMethods:ReadonlyMap<string,NonNullable<RuntimeGlobalBinding["normalResult"]>>=new Map(
    [...runtimeObjectPrototypeDescriptors].map(([name,descriptor])=>[name,descriptor.normalResult]),
);

/** Native Error constructor identities come from the Realm binding table. */
export const runtimeErrorKinds: ReadonlyMap<string,string> = new Map(
    [...fs.readFileSync(path.join(resolvePackageRoot(), "runtime/tsc_global_bindings.def"), "utf8")
        .matchAll(/^TSC_GLOBAL_INTRINSIC\((\w+), tsc_error_constructor_value\(TSC_ERROR_(\w+)\), OBJECT\)$/gm)]
        .map(([,name,kind])=>[name!,kind!] as const),
);

/** Iterator prototype member locations use the native publication tables. */
export const runtimeIteratorMethods: ReadonlySet<string> = new Set(
    ["tsc_iterator_helpers.def","tsc_iterator_consumers.def"].flatMap(filename=>
        [...fs.readFileSync(path.join(resolvePackageRoot(),"runtime",filename),"utf8")
            .matchAll(/^TSC_ITERATOR_(?:HELPER|CONSUMER)\((\w+), /gm)].map(match=>match[1]!)),
);

/** Each Iterator.prototype helper and consumer's `length`, from the same tables. */
export const runtimeIteratorMethodLengths: ReadonlyMap<string,number> = new Map(
    ["tsc_iterator_helpers.def","tsc_iterator_consumers.def"].flatMap(filename=>
        [...fs.readFileSync(path.join(resolvePackageRoot(),"runtime",filename),"utf8")
            .matchAll(/^TSC_ITERATOR_(?:HELPER|CONSUMER)\((\w+), \w+, (\d+)\)$/gm)].map(match=>[match[1]!,Number(match[2])] as const)),
);

/** Promise source members project the native publication collection. */
export const runtimePromiseMethods:ReadonlyMap<string,{length:number;static:boolean}>=new Map(
    [...fs.readFileSync(path.join(resolvePackageRoot(),"runtime/tsc_promise.c"),"utf8")
        .matchAll(/\{ "(\w+)", (\d+), promise_(?:static|prototype)_\w+, (true|false)(?:, \w+)? \}/g)]
        .map(([,name,length,isStatic])=>[name!,{length:Number(length),static:isStatic==="true"}] as const),
);

/** Both generator prototypes publish the same native completion collection. */
export const runtimeGeneratorMethods:ReadonlyMap<string,{length:number;completion:"NORMAL"|"RETURN"|"THROW"}>=(()=>{
    const source=fs.readFileSync(path.join(resolvePackageRoot(),"runtime/tsc_iterator.c"),"utf8");
    const table=/static const struct \{ const char\* name; tsc_completion_kind_t kind; \} methods\[\] = \{([\s\S]*?)\};/.exec(source);
    const length=/\(void\*\)&methods\[index\]\.kind,\s*(\d+),\s*name/.exec(source);
    if(!table||!length)throw new Error("invalid native generator method publication");
    const methods=new Map<string,{length:number;completion:"NORMAL"|"RETURN"|"THROW"}>();
    const rest=table[1]!.replace(/\{ "(\w+)", TSC_COMPLETION_(NORMAL|RETURN|THROW) \}/g,(_row,name:string,completion:"NORMAL"|"RETURN"|"THROW")=>{
        if(methods.has(name))throw new Error("duplicate native generator method publication");
        methods.set(name,{length:Number(length[1]),completion});return "";
    });
    if(!methods.size||rest.replace(/[\s,]/g,""))throw new Error("invalid native generator method publication");
    return methods;
})();

/** Dynamic callable names and tags retain native descriptor identity. */
export const runtimeDynamicFunctionDescriptors:ReadonlyMap<string,{name:string;generator:boolean;asynchronous:boolean}>=(()=>{
    const source=fs.readFileSync(path.join(resolvePackageRoot(),"runtime/tsc_core.c"),"utf8"),table=/dynamic_function_descriptors\[\] = \{([\s\S]*?)\};/.exec(source);
    if(!table)throw new Error("invalid native dynamic function descriptor collection");
    const result=new Map<string,{name:string;generator:boolean;asynchronous:boolean}>();
    const rest=table[1]!.replace(/\{ TSC_DYNAMIC_FUNCTION_(\w+), "(\w+)", "[^"]+", TSC_INTRINSIC_DEFAULT_\w+, (true|false), (true|false) \}/g,(_row,_kind:string,name:string,generator:string,asynchronous:string)=>{
        const gen=generator==="true",async=asynchronous==="true",kind=async?gen?"async-generator":"async":gen?"generator":"ordinary";
        if(result.has(kind))throw new Error("duplicate native dynamic function descriptor");result.set(kind,{name,generator:gen,asynchronous:async});return "";
    });
    if(!result.size||rest.replace(/[\s,]/g,""))throw new Error("invalid native dynamic function descriptor collection");return result;
})();

/** The native ToPropertyDescriptor reads are the canonical ordered fields. */
export const runtimeDescriptorFields: readonly {name:string;kind:"boolean"|"value"|"callable"}[] =
    [...fs.readFileSync(path.join(resolvePackageRoot(),"runtime/tsc_value.c"),"utf8")
        .matchAll(/out\.has_(\w+) = descriptor_field\(desc, "(\w+)", /g)]
        .map(([,slot,name])=>({name:name!,kind:slot==="value"?"value":slot==="getter"||slot==="setter"?"callable":"boolean"}));

/** Primitive owner brands and constructible wrappers come from the native
 * descriptor collection and its actual constructor publications. */
const primitiveSource=fs.readFileSync(path.join(resolvePackageRoot(),"runtime/tsc_value.c"),"utf8");
const objectStaticMethods=/static const tsc_object_static_method_t object_static_methods\[\] = \{([\s\S]*?)\n\};/.exec(primitiveSource)?.[1];
if(!objectStaticMethods)throw new Error("missing canonical Object constructor method collection");
export const runtimeObjectStaticMethods:ReadonlyMap<string,{length:number}>=new Map(
    [...objectStaticMethods.matchAll(/\{ "(\w+)", \d+, ([\d.]+),/g)].map(([,name,length])=>[name!,{length:Number(length)}]),
);
const reflectMethods=/static const tsc_reflect_method_descriptor_t reflect_method_descriptors\[\] = \{([\s\S]*?)\n\};/.exec(primitiveSource)?.[1];
if(!reflectMethods)throw new Error("missing canonical Reflect method collection");
export const runtimeReflectMethods:ReadonlyMap<string,{length:number}>=new Map(
    [...reflectMethods.matchAll(/TSC_REFLECT_METHOD\("(\w+)", ([\d.]+),/g)].map(([,name,length])=>[name!,{length:Number(length)}]),
);
export const runtimeObjectConstructorOwnKeys:ReadonlySet<string|symbol>=new Set([
    "name","length","prototype",...runtimeObjectStaticMethods.keys(),
    ...[...(/static const tsc_object_integrity_operation_t object_integrity_operations\[\] = \{([\s\S]*?)\n\};/.exec(primitiveSource)?.[1]??"").matchAll(/\{ "(\w+)"/g)].map(match=>match[1]!),
]);
const primitiveConstructors=new Set([...primitiveSource.matchAll(/tsc_value_t tsc_(\w+)_constructor_value\(void\) \{ return primitive_constructor_value\(&primitive_\w+\); \}/g)].map(match=>match[1]!));
export const runtimePrimitiveDescriptors:ReadonlyMap<string,{kind:string;constructible:boolean}>=new Map(
    [...primitiveSource.matchAll(/\{ TSC_PRIMITIVE_(\w+), "(\w+)", \d+, NULL, 0, false, TSC_INTRINSIC_DEFAULT_\w+_PROTOTYPE \}/g)]
        .map(([,kind,name])=>[name!,{kind:kind!.toLowerCase(),constructible:primitiveConstructors.has(kind!.toLowerCase())}]),
);
function primitiveMethodNames(table:string):string[]{const body=new RegExp("static const [^;]+\\b"+table+"\\[\\] = \\{([\\s\\S]*?)\\n\\};").exec(primitiveSource)?.[1];if(!body)throw new Error("missing canonical primitive method table "+table);return [...body.matchAll(/\{ "(\w+)"/g)].map(match=>match[1]!);}
/** String.prototype method identities with their native lengths (the canonical runtime table). */
export const runtimeStringPrototypeMethods:ReadonlyMap<string,{length:number}>=new Map(
    [...(/static const [^;]+\bstring_prototype_methods\[\] = \{([\s\S]*?)\n\};/.exec(primitiveSource)?.[1]??"").matchAll(/\{ "(\w+)", \d+, ([0-9.]+), TSC_STRING_PROTOTYPE_\w+ \}/g)]
        .map(match=>[match[1]!,{length:Number(match[2])}] as const));
if(!runtimeStringPrototypeMethods.size)throw new Error("missing native String.prototype method descriptors");
export const runtimePrimitivePrototypeMembers:ReadonlyMap<string,readonly string[]>=new Map([
    ["string",[...primitiveMethodNames("string_prototype_methods"),...[...primitiveSource.matchAll(/\(tsc_object_t\*\)value_ptr\(prototype\),\s*tsc_str_from_lit\("(\w+)"/g)].map(match=>match[1]!)]],
    ["number",primitiveMethodNames("number_format_methods")],
]);

/** The native well-known Symbol table is the canonical identity collection. */
export const runtimeWellKnownSymbolDescriptions: ReadonlyMap<string, string> = new Map(
    fs.readFileSync(path.join(resolvePackageRoot(), "runtime/tsc_builtin.c"), "utf8")
        .split(/\r?\n/).filter(line => line.includes(" = TSC_WELL_KNOWN_SYMBOL_ENTRY("))
        .map(line => {
            const row = /TSC_WELL_KNOWN_SYMBOL_ENTRY\("([^"\n]+)", "([^"\n]+)", "[^"\n]+"\)/.exec(line);
            if (!row) throw new Error("invalid canonical well-known Symbol descriptor");
            return [row[1]!, row[2]!] as const;
        }),
);

export const runtimeGlobalBindings: ReadonlyMap<string, RuntimeGlobalBinding> = new Map(
    [...(fs.readFileSync(path.join(resolvePackageRoot(), "runtime/tsc_global_bindings.def"), "utf8") + "\n" + [...runtimeCallbackTimerDescriptors.keys()]
            .map(name => `TSC_GLOBAL_INTRINSIC(${name}, collection, NON_STRING)`).join("\n")
        + "\n" + [...runtimeTypedArrayDescriptors.keys()]
            .map(name => `TSC_GLOBAL_INTRINSIC(${name}, collection, OBJECT)`).join("\n"))
        .matchAll(/^TSC_GLOBAL_(INTRINSIC|FUNCTION|VALUE)\((\w+), (.*)\)$/gm)]
        .map(([, kind, name, operands]) => {
            const attributes = operands!.match(/, (true|false), (true|false)$/);
            const functionAttributes = kind === "FUNCTION"
                ? operands!.match(/, (true|false), (true|false), \d+, \w+$/) : null;
            const result = kind === "VALUE" ? undefined : operands!.match(/, (NON_STRING|BOOLEAN|OBJECT|UNKNOWN|NOT_CALLABLE|PRIMITIVE_STRING)$/)?.[1];
            if (kind !== "VALUE" && !result) throw new Error("invalid canonical Realm call result category");
            if (kind === "VALUE" && !attributes) throw new Error("invalid canonical Realm binding attributes");
            if (kind === "FUNCTION" && !functionAttributes) throw new Error("invalid canonical Realm function attributes");
            const length = kind === "FUNCTION" ? Number(operands!.split(",")[0]) : undefined;
            if (kind === "FUNCTION" && !Number.isInteger(length)) throw new Error("invalid canonical Realm function length");
            return [name!, {
                kind: kind!.toLowerCase() as RuntimeGlobalBinding["kind"],
                ...(length === undefined ? {} : {length}),
                writable: kind !== "VALUE" || attributes![1] === "true",
                configurable: kind !== "VALUE" || attributes![2] === "true",
                enumerable: functionAttributes?.[2] === "true",
                ...(result ? {normalResult: result.toLowerCase().replaceAll("_", "-") as RuntimeGlobalBinding["normalResult"]} : {}),
            }] as const;
        }),
);

/** Buffer module admission shares the native export owner collection. */
export const runtimeBufferExports: ReadonlySet<string> = new Set(
    [...fs.readFileSync(path.join(resolvePackageRoot(), "runtime/tsc_buffer_exports.def"), "utf8")
        .matchAll(/^TSC_BUFFER_EXPORT\((\w+), /gm)].map(match => match[1]!),
);
if (!runtimeBufferExports.size) throw new Error("missing canonical Buffer module exports");

/** Runtime export identity, role decoding and source metadata share this table. */
export const runtimeChildProcessOperations: ReadonlyMap<string, {readonly arity:number;readonly result:string}> = new Map(
    [...fs.readFileSync(path.join(resolvePackageRoot(), "runtime/tsc_child_process_operations.def"), "utf8")
        .matchAll(/^TSC_CHILD_PROCESS_OPERATION\((\w+), \w+, \w+, (\w+), (\d+)\)$/gm)]
        .map(([,name,result,arity])=>[name!,{arity:Number(arity),result:result!}]),
);
if (!runtimeChildProcessOperations.size) throw new Error("missing canonical child process operations");

/** Native prototype installers and source profiles share the same rows. */
function nativePrototypeMethods(file:string,macro:string):ReadonlyMap<string,{implementation:string;length:number}> {
 const methods=new Map<string,{implementation:string;length:number}>(),rowPattern=new RegExp("^"+macro+"\\((\\w+), (\\w+), (\\d+)\\)$");
 for(const line of fs.readFileSync(path.join(resolvePackageRoot(),"runtime",file),"utf8").split(/\r?\n/)){
  if(!line.trim())continue;
  const row=rowPattern.exec(line);
  if(!row||methods.has(row[1]!))throw new Error("native prototype collection cannot be represented");
  methods.set(row[1]!,{implementation:row[2]!,length:Number(row[3])});
 }
 if(!methods.size)throw new Error("native prototype collection cannot be represented");
 return methods;
}
export const runtimeArrayPrototypeMethods=nativePrototypeMethods("tsc_array_prototype_methods.def","TSC_ARRAY_PROTOTYPE_METHOD");
export const runtimeFunctionPrototypeMethods=nativePrototypeMethods("tsc_function_prototype_methods.def","TSC_FUNCTION_PROTOTYPE_METHOD");
export const runtimeFunctionRestrictedProperties:readonly string[]=(()=>{
 const names=new Set<string>();
 for(const line of fs.readFileSync(path.join(resolvePackageRoot(),"runtime/tsc_function_restricted_properties.def"),"utf8").split(/\r?\n/)){
  if(!line.trim())continue;
  const row=/^TSC_FUNCTION_RESTRICTED_PROPERTY\((\w+)\)$/.exec(line);
  if(!row||names.has(row[1]!))throw new Error("native prototype collection cannot be represented");
  names.add(row[1]!);
 }
 if(!names.size)throw new Error("native prototype collection cannot be represented");
 return [...names];
})();

/** The native String constructor installer is the canonical static method table. */
export const runtimeStringStaticMethods:ReadonlyMap<string,{implementation:string;length:number}>=(()=>{
 const source=fs.readFileSync(path.join(resolvePackageRoot(),"runtime/tsc_value.c"),"utf8");
 const table=/static const tsc_string_static_method_t string_static_methods\[\] = \{([\s\S]*?)\n\};/.exec(source);
 if(!table)throw new Error("native String static collection cannot be represented");
 const methods=new Map<string,{implementation:string;length:number}>();
 for(const line of table[1]!.split(/\r?\n/)){
  if(!line.trim())continue;
  const row=/^    \{ "(\w+)", (\d+), (\d+)\.0, (\w+) \},$/.exec(line);
  if(!row||methods.has(row[1]!)||row[1]!.length!==Number(row[2]))throw new Error("native String static collection cannot be represented");
  methods.set(row[1]!,{implementation:row[4]!,length:Number(row[3])});
 }
 if(!methods.size)throw new Error("native String static collection cannot be represented");return methods;
})();
