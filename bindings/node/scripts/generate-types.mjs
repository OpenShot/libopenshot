#!/usr/bin/env node
// @ts-check
/**
 * Generate a typed TypeScript module for the libopenshot Node-API addon.
 *
 * Input:  the XML parse tree SWIG writes with `-xmlout` while generating the
 *         Node-API wrapper (so it reflects exactly what was wrapped, after
 *         %rename / %ignore / %extend / %template and the build's #defines).
 * Output: a .ts module that re-exports every wrapped class, function and
 *         constant from the native addon with TypeScript types.
 *
 * Each wrapped C++ class `Foo` becomes:
 *   export interface Foo extends Base { ...instance members... }
 *   export interface FooConstructor { new (...): Foo; readonly prototype: Foo; ...statics... }
 *   export const Foo: FooConstructor = native.Foo;
 *
 * Usage: node generate-types.mjs <openshot.xml> <out.ts> [loader import path]
 *
 * Copyright (c) 2008-2026 OpenShot Studios, LLC
 *
 * SPDX-License-Identifier: LGPL-3.0-or-later
 */
import { readFileSync, writeFileSync, mkdirSync } from "node:fs";
import { dirname } from "node:path";

const [, , xmlPath, outPath, loaderPath = "./loader"] = process.argv;
if (!xmlPath || !outPath) {
    process.stderr.write("usage: generate-types.mjs <openshot.xml> <out.ts> [loader import path]\n");
    process.exit(2);
}

/* ------------------------------------------------------------------------
 * Minimal parser for SWIG's XML (regular structure, quoted attributes)
 * ---------------------------------------------------------------------- */

/** @typedef {{tag: string, attrs: Record<string, string>, children: XNode[], parms: Record<string,string>[], bases: string[], parent?: XNode}} XNode */

/** @param {string} s */
function unescapeXml(s) {
    return s.replace(/&(lt|gt|amp|quot|apos|#\d+|#x[0-9a-f]+);/gi, (_m, e) => {
        switch (e) {
            case "lt": return "<";
            case "gt": return ">";
            case "amp": return "&";
            case "quot": return '"';
            case "apos": return "'";
            default:
                return String.fromCodePoint(e[1] === "x" || e[1] === "X" ? parseInt(e.slice(2), 16) : parseInt(e.slice(1), 10));
        }
    });
}

/** @param {string} s */
function parseTagAttrs(s) {
    /** @type {Record<string,string>} */
    const out = {};
    for (const m of s.matchAll(/([\w:.-]+)="([^"]*)"/g)) {
        out[m[1]] = unescapeXml(m[2]);
    }
    return out;
}

/** @param {string} xml @returns {XNode} */
function parseXml(xml) {
    /** @type {XNode} */
    const root = { tag: "#root", attrs: {}, children: [], parms: [], bases: [] };
    /** @type {XNode[]} */
    const stack = [root];
    const re = /<(\/?)([A-Za-z_][\w]*)((?:\s+[\w:.-]+="[^"]*")*)\s*(\/?)>/g;
    /** owner of attributes: nearest element that isn't a structural list */
    const owner = () => {
        for (let i = stack.length - 1; i >= 0; i--) {
            const t = stack[i].tag;
            if (t !== "attributelist" && t !== "baselist" && t !== "parmlist") {
                return stack[i];
            }
        }
        return root;
    };
    for (const m of xml.matchAll(re)) {
        const [, closing, tag, rawAttrs, selfClosing] = m;
        if (closing) {
            if (stack.length > 1) {
                stack.pop();
            }
            continue;
        }
        const attrs = parseTagAttrs(rawAttrs);
        if (tag === "attribute") {
            owner().attrs[attrs.name] = attrs.value ?? "";
            continue;
        }
        if (tag === "base") {
            owner().bases.push(attrs.name);
            continue;
        }
        const parent = stack[stack.length - 1];
        /** @type {XNode} */
        const node = { tag, attrs: {}, children: [], parms: [], bases: [], parent };
        if (tag === "parm") {
            // parm attributes live in its own attributelist; collect after close
            const pOwner = owner();
            pOwner.children.push(node);
        } else {
            parent.children.push(node);
        }
        if (!selfClosing) {
            stack.push(node);
        }
    }
    // Attach parm nodes to their owning declarations
    /** @param {XNode} n */
    const fixParms = (n) => {
        const keep = [];
        for (const c of n.children) {
            if (c.tag === "parm") {
                n.parms.push(c.attrs);
            } else {
                keep.push(c);
            }
        }
        n.children = keep;
        for (const c of n.children) {
            fixParms(c);
        }
    };
    fixParms(root);
    return root;
}

/* ------------------------------------------------------------------------
 * SWIG type strings, e.g. "r.q(const).std::vector<(p.openshot::Clip)>"
 * ---------------------------------------------------------------------- */

/** Split a SWIG type string into prefix elements and a base type.
 * @param {string} t @returns {{prefix: string[], base: string}} */
function splitType(t) {
    const prefix = [];
    let depth = 0, start = 0;
    for (let i = 0; i < t.length; i++) {
        const c = t[i];
        if (c === "(" || c === "<") {
            depth++;
        } else if (c === ")" || c === ">") {
            depth--;
        } else if (c === "." && depth === 0) {
            prefix.push(t.slice(start, i));
            start = i + 1;
        }
    }
    return { prefix, base: t.slice(start) };
}

/** Parse "name<(a,b)>" into name and template argument type strings.
 * @param {string} base */
function splitTemplate(base) {
    const i = base.indexOf("<(");
    if (i < 0 || !base.endsWith(")>")) {
        return { name: base.trim(), args: /** @type {string[]} */ ([]) };
    }
    const inner = base.slice(i + 2, -2);
    const args = [];
    let depth = 0, start = 0;
    for (let j = 0; j < inner.length; j++) {
        const c = inner[j];
        if (c === "(" || c === "<") {
            depth++;
        } else if (c === ")" || c === ">") {
            depth--;
        } else if (c === "," && depth === 0) {
            args.push(inner.slice(start, j));
            start = j + 1;
        }
    }
    args.push(inner.slice(start));
    return { name: base.slice(0, i).trim(), args: args.map((a) => a.trim()) };
}

/** Return-type prefix from a function decl like "q(const).f(int).p."
 * @param {string} decl */
function returnPrefix(decl) {
    const { prefix } = splitType(decl + "X");
    const f = prefix.findIndex((e) => e.startsWith("f("));
    return f < 0 ? prefix : prefix.slice(f + 1);
}

const NUMBER_TYPES = new Set([
    "short", "unsigned short", "int", "unsigned int", "unsigned", "signed", "long", "unsigned long",
    "long long", "unsigned long long", "float", "double", "long double", "size_t", "ssize_t",
    "ptrdiff_t", "int8_t", "uint8_t", "int16_t", "uint16_t", "int32_t", "uint32_t", "int64_t",
    "uint64_t", "intptr_t", "uintptr_t", "signed char", "unsigned char", "std::size_t",
    "std::int64_t", "std::uint64_t", "std::int32_t", "std::uint32_t", "std::uint8_t",
]);

/* Types converted to plain JS values by OPENSHOT_NODE_NATIVE (node_typemaps.i) */
const NATIVE_SEQUENCES = new Set(["std::vector", "std::list"]);

/* ------------------------------------------------------------------------
 * Collect declarations
 * ---------------------------------------------------------------------- */

const xml = readFileSync(xmlPath, "utf8");
const root = parseXml(xml);

/** @type {Map<string, XNode>} C++ qualified name -> class node */
const classesByCpp = new Map();
/** @type {Map<string, XNode>} JS name -> class node */
const classesByJs = new Map();
/** @type {Map<string, string>} typedef name -> SWIG type */
const typedefs = new Map();
/** @type {Set<string>} */
const enumNames = new Set();
/** @type {XNode[]} */
const globals = [];
/** shared_ptr element types handled by OPENSHOT_NODE_SHARED_PTR */
const sharedPtrTypes = new Set();
/** std::list<T*> element types handled by OPENSHOT_NODE_PTR_LIST */
const ptrListTypes = new Set();

/** @param {XNode} n @param {string} ns */
function qualify(n, ns) {
    const name = n.attrs.name ?? "";
    return name.includes("::") || !ns ? name : `${ns}::${name}`;
}

/** @param {XNode} n */
const isIgnored = (n) => n.attrs.feature_ignore === "1";

/** @param {XNode} n @param {string} ns @param {boolean} inClass */
function collect(n, ns, inClass) {
    for (const c of n.children) {
        switch (c.tag) {
            case "namespace":
                collect(c, ns ? `${ns}::${c.attrs.name}` : c.attrs.name, false);
                break;
            case "include":
            case "extend":
            case "insert":
            case "module":
            case "top":
                collect(c, ns, inClass);
                break;
            case "template":
                // %template instantiations appear as sibling class nodes
                break;
            case "class":
                if (!isIgnored(c) && c.attrs.sym_name) {
                    const cpp = c.attrs.name.includes("::") ? c.attrs.name : qualify(c, ns);
                    classesByCpp.set(cpp, c);
                    if (c.attrs.is_wrapped === "1" || c.attrs.member_functions !== undefined) {
                        classesByJs.set(c.attrs.sym_name, c);
                    }
                    if (c.attrs.classtype) {
                        classesByCpp.set(c.attrs.classtype, c);
                    }
                }
                if (!inClass) {
                    collect(c, c.attrs.name?.includes("::") ? c.attrs.name : qualify(c, ns), true);
                }
                break;
            case "enum":
                if (c.attrs.name) {
                    enumNames.add(qualify(c, ns)).add(c.attrs.name);
                }
                if (!inClass) {
                    for (const item of c.children) {
                        if (item.tag !== "enumitem") {
                            continue;
                        }
                        // enum class items are exported as <Enum>_<Item> (as in Python)
                        if (c.attrs.scopedenum && item.attrs.sym_name && c.attrs.sym_name) {
                            item.attrs.sym_name = `${c.attrs.sym_name}_${item.attrs.sym_name}`;
                        }
                        globals.push(item);
                    }
                }
                break;
            case "cdecl":
                if (c.attrs.kind === "typedef") {
                    typedefs.set(qualify(c, ns), c.attrs.type);
                    typedefs.set(c.attrs.name, c.attrs.type);
                } else if (!inClass && !c.attrs.ismember) {
                    globals.push(c);
                }
                break;
            case "constant":
                if (!inClass) {
                    globals.push(c);
                }
                break;
            case "typemap":
                for (const item of c.children) {
                    if (item.tag !== "typemapitem") {
                        continue;
                    }
                    const code = c.attrs.code ?? "";
                    const ty = item.parms[0]?.type ?? item.attrs.type ?? "";
                    if (c.attrs.method === "out" && code.includes("WrapShared<")) {
                        const m = /^std::shared_ptr<\((.*)\)>$/.exec(ty);
                        if (m) {
                            sharedPtrTypes.add(m[1]);
                        }
                    }
                    if (c.attrs.method === "out" && code.includes("WrapPtrSeq(")) {
                        const m = /^std::list<\(p\.(.*)\)>$/.exec(ty);
                        if (m) {
                            ptrListTypes.add(m[1]);
                        }
                    }
                }
                break;
            default:
                break;
        }
    }
}
collect(root, "", false);

/* ------------------------------------------------------------------------
 * Type mapping
 * ---------------------------------------------------------------------- */

/** @param {string} name */
function resolveTypedef(name) {
    const seen = new Set();
    let cur = name;
    while (typedefs.has(cur) && !seen.has(cur)) {
        seen.add(cur);
        const next = typedefs.get(cur) ?? cur;
        if (splitType(next).prefix.length) {
            break;
        } // pointer typedefs: leave as is
        cur = next;
    }
    return cur;
}

/** Find a wrapped class for a C++ name (qualified or not). @param {string} name */
function findClass(name) {
    const candidates = [name, `openshot::${name}`, resolveTypedef(name)];
    for (const cand of candidates) {
        const c = classesByCpp.get(cand);
        if (c && classesByJs.has(c.attrs.sym_name)) {
            return c;
        }
    }
    // Template instantiation names may differ in spacing/qualification
    const norm = canonical(name);
    for (const [cpp, c] of classesByCpp) {
        if (canonical(cpp) === norm && classesByJs.has(c.attrs.sym_name)) {
            return c;
        }
    }
    return undefined;
}

/** Canonical form of a type for comparisons. @param {string} t @returns {string} */
function canonical(t) {
    const { prefix, base } = splitType(t);
    const { name, args } = splitTemplate(base);
    let n = resolveTypedef(name).replace(/^openshot::/, "");
    if (n === "string") {
        n = "std::string";
    }
    // drop std::less<..> / std::allocator<..> defaults
    const a = args.filter((x) => !/^std::(less|allocator)</.test(x)).map(canonical);
    return prefix.join(".") + (prefix.length ? "." : "") + n + (a.length ? `<(${a.join(",")})>` : "");
}

/** Is this an enum type? @param {string} name */
const isEnum = (name) => enumNames.has(name) || enumNames.has(name.replace(/^openshot::/, ""))
    || enumNames.has(`openshot::${name}`);

/**
 * Map a SWIG type to a TypeScript type.
 * @param {string} t SWIG type string
 * @param {'in'|'out'} dir
 * @returns {string}
 */
function tsType(t, dir) {
    const { prefix, base } = splitType(t);
    const quals = prefix.filter((e) => !e.startsWith("q("));
    const { name: rawName, args } = splitTemplate(base);
    const name = resolveTypedef(rawName);

    if (quals.some((e) => e.startsWith("a(") || e.startsWith("f(") || e.startsWith("m("))) {
        return "SwigObject";
    }
    const pointers = quals.filter((e) => e === "p").length;
    const isRef = quals.includes("r") || quals.includes("z");

    if (name === "void") {
        return pointers ? "SwigObject" : "void";
    }
    if (name === "char" || name === "signed char") {
        if (pointers === 1 && name === "char") {
            return "string";
        }
        if (pointers === 0) {
            return "string";
        }
    }
    if (pointers > 1) {
        return "SwigObject";
    }

    if (pointers === 0) {
        if (name === "bool") {
            return "boolean";
        }
        if (NUMBER_TYPES.has(name)) {
            return "number";
        }
        if (name === "std::string" || name === "string") {
            return "string";
        }
        if (isEnum(name)) {
            return enumTypeName(name);
        }
        if (name === "openshot_node::ByteBuffer") {
            return "Buffer | null";
        }
        if (name === "std::shared_ptr" && args.length === 1) {
            const inner = canonical(args[0]);
            const known = [...sharedPtrTypes].some((s) => canonical(s) === inner);
            if (known) {
                const cls = findClass(splitType(args[0]).base);
                return `${cls ? cls.attrs.sym_name : "SwigObject"} | null`;
            }
            return "SwigObject";
        }
        if (name === "std::list" && args.length >= 1 && splitType(args[0]).prefix.includes("p")) {
            const elem = splitType(args[0]).base;
            const known = [...ptrListTypes].some((s) => canonical(s) === canonical(elem));
            const cls = findClass(elem);
            if (known && cls) {
                return `${cls.attrs.sym_name}[]`;
            }
            return "SwigObject";
        }
        if (name === "std::vector" && args.length >= 1 && splitTemplate(splitType(args[0]).base).name === "std::shared_ptr") {
            const sp = splitTemplate(splitType(args[0]).base);
            const cls = findClass(splitType(sp.args[0]).base);
            if (cls && [...sharedPtrTypes].some((s) => canonical(s) === canonical(sp.args[0]))) {
                return `${cls.attrs.sym_name}[]`;
            }
            return "SwigObject";
        }
        // Wrapped template instantiations (e.g. CoordinateVector) take priority
        const cls = findClass(base);
        if (cls) {
            return cls.attrs.sym_name;
        }
        const native = nativeType(name, args);
        if (native) {
            return native;
        }
        return "SwigObject";
    }

    // single pointer / reference to a class
    const cls = findClass(base);
    if (cls) {
        if (isRef) {
            return cls.attrs.sym_name;
        }
        return `${cls.attrs.sym_name} | null`;
    }
    if (isRef) {
        return tsType(base, dir);
    }
    if (NUMBER_TYPES.has(name) || name === "bool") {
        return "SwigObject";
    }
    const native = nativeType(name, args);
    if (native) {
        return native;
    } // pointer to a natively converted container (member variable)
    return "SwigObject";
}

/** TS type for value containers converted by OPENSHOT_NODE_NATIVE.
 * @param {string} name @param {string[]} args @returns {string|undefined} */
function nativeType(name, args) {
    const elem = (/** @type {string} */ a) => {
        const r = tsType(a, "out");
        return r === "SwigObject" ? undefined : r;
    };
    if (NATIVE_SEQUENCES.has(name) && args.length >= 1) {
        const e = elem(args[0]);
        if (!e) {
            return undefined;
        }
        return /[ |]/.test(e) ? `Array<${e}>` : `${e}[]`;
    }
    if (name === "std::pair" && args.length === 2) {
        const a = elem(args[0]), b = elem(args[1]);
        return a && b ? `[${a}, ${b}]` : undefined;
    }
    if (name === "std::map" && args.length >= 2 && canonical(args[0]) === "std::string") {
        const v = elem(args[1]);
        return v ? `Record<string, ${v}>` : undefined;
    }
    return undefined;
}

/** @type {Map<string,string>} */
const enumAliases = new Map();
/** @param {string} name */
function enumTypeName(name) {
    const short = name.split("::").pop() ?? name;
    if (!/^[A-Za-z_]\w*$/.test(short) || classesByJs.has(short)) {
        return "number";
    }
    enumAliases.set(short, name);
    return short;
}

/* ------------------------------------------------------------------------
 * Emit
 * ---------------------------------------------------------------------- */

const RESERVED = new Set([
    "break", "case", "catch", "class", "const", "continue", "debugger", "default", "delete", "do",
    "else", "enum", "export", "extends", "false", "finally", "for", "function", "if", "import", "in",
    "instanceof", "new", "null", "return", "super", "switch", "this", "throw", "true", "try",
    "typeof", "var", "void", "while", "with", "yield", "let", "static", "implements", "interface",
    "package", "private", "protected", "public", "await", "arguments", "eval",
]);

/** @param {Record<string,string>[]} parms @returns {string} */
function paramList(parms) {
    const visible = parms.filter((p) => p.type !== "v(...)" && p.type !== "void");
    // compactdefaultargs: a parameter is optional when it and all following ones have defaults
    let firstOptional = visible.length;
    for (let i = visible.length - 1; i >= 0; i--) {
        if (visible[i].value !== undefined) {
            firstOptional = i;
        } else {
            break;
        }
    }
    const used = new Set();
    return visible.map((p, i) => {
        let name = (p.name ?? "").replace(/\W/g, "_") || `arg${i}`;
        if (RESERVED.has(name) || /^\d/.test(name)) {
            name = `${name}_`;
        }
        while (used.has(name)) {
            name = `${name}_`;
        }
        used.add(name);
        const opt = i >= firstOptional ? "?" : "";
        return `${name}${opt}: ${tsType(p.type, "in")}`;
    }).join(", ");
}

/** @param {XNode} fn */
function returnType(fn) {
    const full = returnPrefix(fn.attrs.decl ?? "").map((e) => e + ".").join("") + (fn.attrs.type ?? "void");
    return tsType(full, "out");
}

/** @param {string} s */
const jsName = (s) => (/^[A-Za-z_$][\w$]*$/.test(s) ? s : JSON.stringify(s));

/** First wrapped base class (Node-API wrappers use single inheritance).
 * @param {XNode} cls */
function baseOf(cls) {
    for (const b of cls.bases) {
        const { name } = splitTemplate(b);
        const c = findClass(b) ?? findClass(name);
        if (c && c !== cls) {
            return c;
        }
    }
    return undefined;
}

/** @param {XNode} cls */
function members(cls) {
    /** @type {XNode[]} */
    const out = [];
    /** @param {XNode} n */
    const walk = (n) => {
        for (const c of n.children) {
            if (c.tag === "extend") {
                walk(c);
            } else if (["cdecl", "constructor", "destructor"].includes(c.tag)) {
                out.push(c);
            }
        }
    };
    walk(cls);
    return out.filter((m) => m.attrs.wrap_name && !isIgnored(m) && (m.attrs.access ?? "public") === "public");
}

/** Which classes are std::vector / std::map instantiations (made iterable at load) */
/** @param {XNode} cls */
function templateKind(cls) {
    const { name, args } = splitTemplate(cls.attrs.name ?? "");
    if (name === "std::vector") {
        return { kind: "vector", elem: tsType(args[0], "out") };
    }
    if (name === "std::map") {
        return { kind: "map", key: tsType(args[0], "out"), value: tsType(args[1], "out") };
    }
    return undefined;
}

const lines = [];
const emit = (/** @type {string} */ s = "") => lines.push(s);

emit("// Generated by bindings/node/scripts/generate-types.mjs from the SWIG parse tree.");
emit("// Do not edit: changes are overwritten when the bindings are rebuilt.");
emit("// SPDX-License-Identifier: LGPL-3.0-or-later");
emit("/* eslint-disable */");
emit(`import { native } from ${JSON.stringify(loaderPath)};`);
emit("import { makeMapIterable, makeVectorIterable } from './iterable';");
emit("");
emit("const n: any = native;");
emit("");
emit("/** An opaque wrapped C++ pointer (a type that has no dedicated JS class). */");
emit("export interface SwigObject {");
emit("    toString(): string;");
emit("}");
emit("");

/** Arity range of a parameter list. @param {Record<string,string>[]} parms */
function arity(parms) {
    const visible = parms.filter((p) => p.type !== "v(...)" && p.type !== "void");
    let min = visible.length;
    for (let i = visible.length - 1; i >= 0 && visible[i].value !== undefined; i--) {
        min = i;
    }
    return { min, max: visible.length };
}

/**
 * @typedef {{sig: string, key: string, min: number, max: number, hiddenFrom?: string}} Overload
 * @typedef {{js: string, cls: XNode, base?: XNode, inst: string[], stat: string[], ctors: string[],
 *            methods: Map<string, Overload[]>, effective?: Map<string, {owner: string, overloads: Overload[]}>}} ClassInfo
 */

/** @type {Map<string, ClassInfo>} */
const infos = new Map();
for (const cls of [...classesByJs.values()].sort((a, b) => a.attrs.sym_name.localeCompare(b.attrs.sym_name))) {
    const js = cls.attrs.sym_name;
    /** @type {ClassInfo} */
    const info = { js, cls, base: baseOf(cls), inst: [], stat: [], ctors: [], methods: new Map() };
    const tk = templateKind(cls);
    for (const m of members(cls)) {
        const name = m.attrs.sym_name;
        if (!name || m.tag === "destructor") {
            continue;
        }
        if (m.tag === "constructor") {
            info.ctors.push(`    new (${paramList(m.parms)}): ${js};`);
            continue;
        }
        const isStatic = m.attrs.storage === "static";
        if (m.attrs.kind === "variable") {
            const ro = m.attrs.feature_immutable === "1" || (m.attrs.type ?? "").startsWith("q(const)") ? "readonly " : "";
            (isStatic ? info.stat : info.inst).push(`    ${ro}${jsName(name)}: ${tsType(m.attrs.type, "out")};`);
        } else if (m.attrs.kind === "function") {
            const sig = `${jsName(name)}(${paramList(m.parms)}): ${returnType(m)}`;
            if (isStatic) {
                info.stat.push(`    ${sig};`);
            } else {
                if (!info.methods.has(name)) {
                    info.methods.set(name, []);
                }
                const list = /** @type {Overload[]} */ (info.methods.get(name));
                const key = m.parms.filter((p) => p.type !== "void").map((p) => tsType(p.type, "in")).join(",");
                if (!list.some((o) => o.key === key)) {
                    list.push({ sig, key, ...arity(m.parms) });
                }
            }
        }
    }
    if (tk?.kind === "vector") {
        info.inst.push(`    [Symbol.iterator](): IterableIterator<${tk.elem}>;`);
    }
    if (tk?.kind === "map") {
        info.inst.push(`    [Symbol.iterator](): IterableIterator<[${tk.key}, ${tk.value}]>;`);
    }
    infos.set(js, info);
}

/*
 * C++ name hiding: a derived class that declares SetJson(string) hides the
 * base's SetJson(int64_t, string), and SWIG reproduces that (each Node-API
 * class gets its own copies of inherited methods, and V8 rejects calling a
 * base class method on a derived object). openshot.i re-exposes the known
 * cases with %extend. Any others are still declared, so derived types stay
 * assignable to their bases, but marked @deprecated (they throw if called).
 */
let hiddenCount = 0;
/** @param {ClassInfo} info @returns {Map<string, {owner: string, overloads: Overload[]}>} */
function effective(info) {
    if (info.effective) {
        return info.effective;
    }
    const baseInfo = info.base ? infos.get(info.base.attrs.sym_name) : undefined;
    const inherited = baseInfo ? effective(baseInfo) : new Map();
    const eff = new Map(inherited);
    for (const [name, own] of info.methods) {
        const prev = inherited.get(name);
        const merged = [...own];
        if (prev) {
            for (const o of prev.overloads) {
                if (own.some((x) => x.key === o.key)) {
                    continue;
                }
                const where = o.hiddenFrom ?? prev.owner;
                merged.push({ ...o, hiddenFrom: where });
                if (!o.hiddenFrom) {
                    hiddenCount++;
                    process.stderr.write(`generate-types: ${info.js}.${name} hides ${where}.${o.sig}` +
                        " (declared @deprecated; add an %extend in openshot.i to make it callable)\n");
                }
            }
        }
        eff.set(name, { owner: info.js, overloads: merged });
    }
    info.effective = eff;
    return eff;
}
for (const info of infos.values()) {
    effective(info);
}

const classBlocks = [];
for (const info of infos.values()) {
    const { js, cls, base } = info;
    const eff = /** @type {Map<string, {owner: string, overloads: Overload[]}>} */ (info.effective);
    const methodLines = [];
    for (const name of info.methods.keys()) {
        for (const o of eff.get(name)?.overloads ?? []) {
            if (o.hiddenFrom) {
                methodLines.push(`    /** @deprecated Hidden by C++ name hiding (declared in ${o.hiddenFrom}); throws if called. */`);
            }
            methodLines.push(`    ${o.sig};`);
        }
    }
    const ext = base ? ` extends ${base.attrs.sym_name}` : " extends SwigObject";
    const block = [];
    block.push(`/** C++ \`${cls.attrs.name}\` */`);
    block.push(`export interface ${js}${ext} {`);
    block.push(...dedupe(info.inst), ...methodLines);
    block.push("}");
    block.push(`export interface ${js}Constructor extends Function {`);
    block.push(...dedupe(info.ctors));
    block.push(`    readonly prototype: ${js};`);
    block.push(...dedupe(info.stat));
    block.push("}");
    block.push(`export const ${js}: ${js}Constructor = n.${js};`);
    const tk = templateKind(cls);
    if (tk?.kind === "vector") {
        block.push(`makeVectorIterable(${js});`);
    }
    if (tk?.kind === "map") {
        block.push(`makeMapIterable(${js});`);
    }
    block.push("");
    classBlocks.push(block.join("\n"));
}

/** @param {string[]} arr */
function dedupe(arr) {
    return [...new Set(arr)];
}

// Globals: functions, variables, constants, enum values
const fnOverloads = new Map();
const consts = [];
for (const g of globals) {
    const name = g.attrs.sym_name;
    if (!name || isIgnored(g) || !g.attrs.wrap_name) {
        continue;
    }
    if (g.tag === "cdecl" && g.attrs.kind === "function") {
        if (!fnOverloads.has(name)) {
            fnOverloads.set(name, []);
        }
        fnOverloads.get(name).push(`(${paramList(g.parms)}): ${returnType(g)}`);
    } else if (g.tag === "cdecl" && g.attrs.kind === "variable") {
        consts.push({ name, type: tsType(g.attrs.type, "out"), mutable: g.attrs.feature_immutable !== "1" });
    } else {
        consts.push({ name, type: tsType(g.attrs.type ?? "int", "out"), mutable: false });
    }
}

for (const [alias, cpp] of [...enumAliases].sort()) {
    emit(`/** C++ enum \`${cpp}\` (values are exported as numeric constants) */`);
    emit(`export type ${alias} = number;`);
}
emit("");
for (const b of classBlocks) {
    emit(b);
}

for (const [name, sigs] of [...fnOverloads].sort()) {
    const uniq = dedupe(sigs);
    emit(`export const ${name}: {`);
    for (const s of uniq) {
        emit(`    ${s};`);
    }
    emit(`} = n.${name};`);
}
emit("");
const seenConst = new Set();
for (const c of consts) {
    if (seenConst.has(c.name) || classesByJs.has(c.name) || fnOverloads.has(c.name)) {
        continue;
    }
    seenConst.add(c.name);
    if (c.mutable) {
        emit(`/** Mutable global: read it through the native module (\`native.${c.name}\`) to see updates. */`);
    }
    emit(`export const ${c.name}: ${c.type} = n.${c.name};`);
}
emit("");
mkdirSync(dirname(outPath), { recursive: true });
writeFileSync(outPath, lines.join("\n"));
process.stdout.write(`generate-types: ${classesByJs.size} classes, ${fnOverloads.size} functions, ${seenConst.size} constants -> ${outPath}\n`);
