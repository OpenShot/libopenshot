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

const XML_ENTITIES = new Map([["lt", "<"], ["gt", ">"], ["amp", "&"], ["quot", "\""], ["apos", "'"]]);

/** Decode a character reference such as "#65" or "#x41". @param {string} ref */
function decodeCharRef(ref) {
    const isHex = /^#x/i.test(ref);
    return String.fromCodePoint(isHex ? parseInt(ref.slice(2), 16) : parseInt(ref.slice(1), 10));
}

/** @param {string} s */
function unescapeXml(s) {
    return s.replace(/&(lt|gt|amp|quot|apos|#\d+|#x[0-9a-f]+);/gi,
        (_m, entity) => XML_ENTITIES.get(entity) ?? decodeCharRef(entity));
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

/** Elements that only group the attributes, bases or parameters of their parent */
const LIST_TAGS = new Set(["attributelist", "baselist", "parmlist"]);

/** Record an <attribute> or <base> on its owner; false for any other tag.
 * @param {XNode} owner @param {string} tag @param {Record<string,string>} attrs */
function applyToOwner(owner, tag, attrs) {
    if (tag === "attribute") {
        owner.attrs[attrs.name] = attrs.value ?? "";
        return true;
    }
    if (tag === "base") {
        owner.bases.push(attrs.name);
        return true;
    }
    return false;
}

/** @param {XNode[]} stack open elements, root first @param {string} tag @param {string} rawAttrs */
function openElement(stack, tag, rawAttrs) {
    const parent = stack[stack.length - 1];
    // Attributes, bases and parameters belong to the nearest element that isn't a list
    const owner = /** @type {XNode} */ (stack.findLast((n) => !LIST_TAGS.has(n.tag)));
    if (applyToOwner(owner, tag, parseTagAttrs(rawAttrs))) {
        return;
    }
    /** @type {XNode} */
    const node = { tag, attrs: {}, children: [], parms: [], bases: [], parent };
    (tag === "parm" ? owner : parent).children.push(node);
    if (!rawAttrs.endsWith("/")) {
        stack.push(node);
    }
}

/** Move parm nodes from the children to the parms of their declarations. @param {XNode} n */
function attachParms(n) {
    n.parms.push(...n.children.filter((c) => c.tag === "parm").map((c) => c.attrs));
    n.children = n.children.filter((c) => c.tag !== "parm");
    n.children.forEach(attachParms);
}

/** @param {string} xml @returns {XNode} */
function parseXml(xml) {
    /** @type {XNode} */
    const root = { tag: "#root", attrs: {}, children: [], parms: [], bases: [] };
    /** @type {XNode[]} */
    const stack = [root];
    // SWIG writes one tag per line (and leaves ">" unescaped in attribute values)
    const re = /^[ \t]*<(\/?)([A-Za-z_]\w*)(.*)>[ \t]*$/gm;
    for (const [, closing, tag, rawAttrs] of xml.matchAll(re)) {
        if (!closing) {
            openElement(stack, tag, rawAttrs);
        } else if (stack.length > 1) {
            stack.pop();
        }
    }
    attachParms(root);
    return root;
}

/* ------------------------------------------------------------------------
 * SWIG type strings, e.g. "r.q(const).std::vector<(p.openshot::Clip)>"
 * ---------------------------------------------------------------------- */

/** Change in nesting depth at each bracket */
const BRACKETS = new Map([["(", 1], ["<", 1], [")", -1], [">", -1]]);

/** @param {string} c */
const depthChange = (c) => BRACKETS.get(c) ?? 0;

/** Split on a separator, ignoring separators nested inside brackets.
 * @param {string} text @param {string} separator */
function splitTopLevel(text, separator) {
    /** @type {string[]} */
    const parts = [];
    let depth = 0;
    let part = "";
    for (const c of text) {
        depth += depthChange(c);
        if (c === separator && depth === 0) {
            parts.push(part);
            part = "";
        } else {
            part += c;
        }
    }
    parts.push(part);
    return parts;
}

/** Split a SWIG type string into prefix elements and a base type.
 * @param {string} t @returns {{prefix: string[], base: string}} */
function splitType(t) {
    const parts = splitTopLevel(t, ".");
    return { prefix: parts.slice(0, -1), base: parts.slice(-1).join() };
}

/** Parse "name<(a,b)>" into name and template argument type strings.
 * @param {string} base */
function splitTemplate(base) {
    const i = base.indexOf("<(");
    if (i < 0 || !base.endsWith(")>")) {
        return { name: base.trim(), args: /** @type {string[]} */ ([]) };
    }
    const args = splitTopLevel(base.slice(i + 2, -2), ",");
    return { name: base.slice(0, i).trim(), args: args.map((a) => a.trim()) };
}

/** Return-type prefix from a function decl like "q(const).f(int).p."
 * @param {string} decl */
function returnPrefix(decl) {
    const { prefix } = splitType(decl + "X");
    const f = prefix.findIndex((e) => e.startsWith("f("));
    return f < 0 ? prefix : prefix.slice(f + 1);
}

const NUMBER_TYPES = [
    "short", "unsigned short", "int", "unsigned int", "unsigned", "signed", "long", "unsigned long",
    "long long", "unsigned long long", "float", "double", "long double", "size_t", "ssize_t",
    "ptrdiff_t", "int8_t", "uint8_t", "int16_t", "uint16_t", "int32_t", "uint32_t", "int64_t",
    "uint64_t", "intptr_t", "uintptr_t", "unsigned char", "std::size_t",
    "std::int64_t", "std::uint64_t", "std::int32_t", "std::uint32_t", "std::uint8_t",
];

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
/** @type {{name: string, node: XNode}[]} JS name and declaration */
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

/** @typedef {(c: XNode, ns: string, inClass: boolean) => void} Collector */

/** @type {Collector} */
function collectNamespace(c, ns) {
    collect(c, ns ? `${ns}::${c.attrs.name}` : c.attrs.name, false);
}

/** @param {XNode} c @param {string} cpp qualified C++ name */
function registerClass(c, cpp) {
    classesByCpp.set(cpp, c);
    if (c.attrs.is_wrapped === "1" || c.attrs.member_functions !== undefined) {
        classesByJs.set(c.attrs.sym_name, c);
    }
    if (c.attrs.classtype) {
        classesByCpp.set(c.attrs.classtype, c);
    }
}

/** @type {Collector} */
function collectClass(c, ns, inClass) {
    const cpp = qualify(c, ns);
    if (!isIgnored(c) && c.attrs.sym_name) {
        registerClass(c, cpp);
    }
    if (!inClass) {
        collect(c, cpp, true);
    }
}

/** JS name of an enum item. @param {XNode} en @param {XNode} item */
function enumItemName(en, item) {
    // enum class items are exported as <Enum>_<Item> (as in Python)
    const isPrefixed = en.attrs.scopedenum && item.attrs.sym_name && en.attrs.sym_name;
    return isPrefixed ? `${en.attrs.sym_name}_${item.attrs.sym_name}` : item.attrs.sym_name;
}

/** @type {Collector} */
function collectEnum(c, ns, inClass) {
    if (c.attrs.name) {
        enumNames.add(qualify(c, ns)).add(c.attrs.name);
    }
    if (!inClass) {
        const items = c.children.filter((item) => item.tag === "enumitem");
        globals.push(...items.map((item) => ({ name: enumItemName(c, item), node: item })));
    }
}

/** @type {Collector} */
function collectDeclaration(c, ns, inClass) {
    if (c.attrs.kind === "typedef") {
        typedefs.set(qualify(c, ns), c.attrs.type);
        typedefs.set(c.attrs.name, c.attrs.type);
    } else if (!inClass && !c.attrs.ismember) {
        globals.push({ name: c.attrs.sym_name, node: c });
    }
}

/** @type {Collector} */
function collectConstant(c, _ns, inClass) {
    if (!inClass) {
        globals.push({ name: c.attrs.sym_name, node: c });
    }
}

/** Helpers called by the "out" typemaps in openshot.i, and the element types they handle */
const TYPEMAP_HELPERS = [
    { helper: "WrapShared<", pattern: /^std::shared_ptr<\((.*)\)>$/, types: sharedPtrTypes },
    { helper: "WrapPtrSeq(", pattern: /^std::list<\(p\.(.*)\)>$/, types: ptrListTypes },
];

/** @param {XNode} item */
const typemapType = (item) => item.parms[0]?.type ?? item.attrs.type ?? "";

/** @param {XNode} item @param {string} code */
function collectTypemapItem(item, code) {
    for (const { pattern, types } of TYPEMAP_HELPERS.filter((h) => code.includes(h.helper))) {
        const match = pattern.exec(typemapType(item));
        if (match) {
            types.add(match[1]);
        }
    }
}

/** @type {Collector} */
function collectTypemap(c) {
    if (c.attrs.method === "out") {
        const items = c.children.filter((item) => item.tag === "typemapitem");
        items.forEach((item) => collectTypemapItem(item, c.attrs.code ?? ""));
    }
}

/** Collector for each tag. Others are skipped, including "template": %template
 * instantiations appear as sibling class nodes.
 * @type {Map<string, Collector>} */
const COLLECTORS = new Map([
    ["namespace", collectNamespace],
    ["include", collect],
    ["extend", collect],
    ["insert", collect],
    ["module", collect],
    ["top", collect],
    ["class", collectClass],
    ["enum", collectEnum],
    ["cdecl", collectDeclaration],
    ["constant", collectConstant],
    ["typemap", collectTypemap],
]);

/** @type {Collector} */
function collect(n, ns, inClass) {
    for (const c of n.children) {
        COLLECTORS.get(c.tag)?.(c, ns, inClass);
    }
}
collect(root, "", false);

/* ------------------------------------------------------------------------
 * Type mapping
 * ---------------------------------------------------------------------- */

/** @param {string} name @param {Set<string>} seen @returns {string} */
function resolveTypedef(name, seen = new Set()) {
    const next = typedefs.get(name);
    // pointer typedefs: leave as is
    if (next === undefined || seen.has(name) || splitType(next).prefix.length > 0) {
        return name;
    }
    return resolveTypedef(next, seen.add(name));
}

/** @param {XNode|undefined} c */
const isWrapped = (c) => c !== undefined && classesByJs.has(c.attrs.sym_name);

/** Find a wrapped class for a C++ name (qualified or not). @param {string} name */
function findClass(name) {
    const candidates = [name, `openshot::${name}`, resolveTypedef(name)];
    return candidates.map((cand) => classesByCpp.get(cand)).find(isWrapped) ?? findCanonicalClass(name);
}

/** Template instantiation names may differ in spacing/qualification. @param {string} name */
function findCanonicalClass(name) {
    const norm = canonical(name);
    for (const [cpp, c] of classesByCpp) {
        if (canonical(cpp) === norm && isWrapped(c)) {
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

/** TypeScript type of C++ types that have no dedicated JS class */
const OPAQUE = "SwigObject";

/** TypeScript types of plain C++ values
 * @type {Map<string, string>} */
const VALUE_TYPES = new Map([
    ...NUMBER_TYPES.map((name) => /** @type {const} */ ([name, "number"])),
    ["void", "void"],
    ["bool", "boolean"],
    ["char", "string"],
    ["signed char", "string"],
    ["string", "string"],
    ["std::string", "string"],
    ["openshot_node::ByteBuffer", "Buffer | null"],
]);

/** @typedef {ReturnType<typeof parseType>} ParsedType */

/** @param {string} t SWIG type string */
function parseType(t) {
    const { prefix, base } = splitType(t);
    const { name, args } = splitTemplate(base);
    return {
        base,
        args,
        name: resolveTypedef(name),
        pointers: prefix.filter((e) => e === "p").length,
        isRef: prefix.includes("r") || prefix.includes("z"),
        // arrays, functions and member pointers
        isOpaque: prefix.some((e) => /^[afm]\(/.test(e)),
    };
}

/**
 * Map a SWIG type to a TypeScript type.
 * @param {string} t SWIG type string
 * @returns {string}
 */
function tsType(t) {
    const type = parseType(t);
    if (type.isOpaque || type.pointers > 1) {
        return OPAQUE;
    }
    return type.pointers === 1 ? pointerType(type) : valueType(type);
}

/** A value, or a reference to one. @param {ParsedType} type */
function valueType(type) {
    const plain = VALUE_TYPES.get(type.name);
    if (plain) {
        return plain;
    }
    if (isEnum(type.name)) {
        return enumTypeName(type.name);
    }
    return POINTER_CONTAINERS.get(type.name)?.(type.args) ?? classOrContainerType(type);
}

/** A single pointer, or a reference to one. @param {ParsedType} type */
function pointerType(type) {
    if (type.name === "char") {
        return "string";
    }
    const cls = findClass(type.base);
    return cls ? classPointerType(cls, type.isRef) : otherPointerType(type);
}

/** @param {XNode} cls @param {boolean} isRef */
function classPointerType(cls, isRef) {
    return isRef ? cls.attrs.sym_name : `${cls.attrs.sym_name} | null`;
}

/** @param {ParsedType} type */
function otherPointerType(type) {
    if (type.isRef && type.name !== "void") {
        return tsType(type.base);
    }
    // e.g. a pointer to a natively converted container (member variable)
    return nativeType(type.name, type.args) ?? OPAQUE;
}

/** Wrapped template instantiations (e.g. CoordinateVector) take priority. @param {ParsedType} type */
function classOrContainerType(type) {
    const cls = findClass(type.base);
    return cls ? cls.attrs.sym_name : nativeType(type.name, type.args) ?? OPAQUE;
}

/** @param {Set<string>} types @param {string} t */
function includesType(types, t) {
    const norm = canonical(t);
    return [...types].some((known) => canonical(known) === norm);
}

/** Array of a wrapped class whose elements a typemap handles.
 * @param {Set<string>} types @param {string} elem */
function classArrayType(types, elem) {
    const cls = findClass(splitType(elem).base);
    return cls && includesType(types, elem) ? `${cls.attrs.sym_name}[]` : OPAQUE;
}

/** @param {string[]} args */
function sharedPtrType(args) {
    if (args.length !== 1) {
        return undefined;
    }
    if (!includesType(sharedPtrTypes, args[0])) {
        return OPAQUE;
    }
    const cls = findClass(splitType(args[0]).base);
    return `${cls ? cls.attrs.sym_name : OPAQUE} | null`;
}

/** @param {string[]} args */
function pointerListType(args) {
    const elem = splitType(args.slice(0, 1).join());
    return elem.prefix.includes("p") ? classArrayType(ptrListTypes, elem.base) : undefined;
}

/** @param {string[]} args */
function sharedPtrVectorType(args) {
    const elem = splitTemplate(splitType(args.slice(0, 1).join()).base);
    return elem.name === "std::shared_ptr" ? classArrayType(sharedPtrTypes, elem.args[0]) : undefined;
}

/** Containers of pointers, converted by OPENSHOT_NODE_SHARED_PTR and OPENSHOT_NODE_PTR_LIST */
const POINTER_CONTAINERS = new Map([
    ["std::shared_ptr", sharedPtrType],
    ["std::list", pointerListType],
    ["std::vector", sharedPtrVectorType],
]);

/** @param {string} t @returns {string|undefined} */
function elementType(t) {
    const r = tsType(t);
    return r === OPAQUE ? undefined : r;
}

/** @param {string[]} args */
function nativeSequenceType(args) {
    const [e] = args.slice(0, 1).map(elementType);
    if (!e) {
        return undefined;
    }
    return /[ |]/.test(e) ? `Array<${e}>` : `${e}[]`;
}

/** @param {string[]} args */
function nativePairType(args) {
    const [a, b] = args.map(elementType);
    return a && b ? `[${a}, ${b}]` : undefined;
}

/** @param {string[]} args */
function nativeMapType(args) {
    const [key, value] = args;
    if (value === undefined || canonical(key) !== "std::string") {
        return undefined;
    }
    const v = elementType(value);
    return v ? `Record<string, ${v}>` : undefined;
}

/** Containers converted to plain JS values by OPENSHOT_NODE_NATIVE */
const NATIVE_CONTAINERS = new Map([
    ["std::vector", nativeSequenceType],
    ["std::list", nativeSequenceType],
    ["std::pair", nativePairType],
    ["std::map", nativeMapType],
]);

/** TS type for value containers converted by OPENSHOT_NODE_NATIVE.
 * @param {string} name @param {string[]} args @returns {string|undefined} */
function nativeType(name, args) {
    return NATIVE_CONTAINERS.get(name)?.(args);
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

/** @param {string} name */
const isInvalidName = (name) => RESERVED.has(name) || /^\d/.test(name);

/** @param {Record<string,string>} p @param {number} i */
function paramName(p, i) {
    const name = (p.name ?? "").replace(/\W/g, "_") || `arg${i}`;
    return isInvalidName(name) ? `${name}_` : name;
}

/** @param {Record<string,string>[]} parms @returns {string} */
function paramList(parms) {
    const visible = parms.filter((p) => p.type !== "v(...)" && p.type !== "void");
    // compactdefaultargs: a parameter is optional when it and all following ones have defaults
    const firstOptional = visible.findLastIndex((p) => p.value === undefined) + 1;
    const used = new Set();
    return visible.map((p, i) => {
        let name = paramName(p, i);
        while (used.has(name)) {
            name = `${name}_`;
        }
        used.add(name);
        const opt = i >= firstOptional ? "?" : "";
        return `${name}${opt}: ${tsType(p.type)}`;
    }).join(", ");
}

/** @param {XNode} fn */
function returnType(fn) {
    const full = returnPrefix(fn.attrs.decl ?? "").map((e) => e + ".").join("") + (fn.attrs.type ?? "void");
    return tsType(full);
}

/** @param {string} s */
const jsName = (s) => (/^[A-Za-z_$][\w$]*$/.test(s) ? s : JSON.stringify(s));

/** First wrapped base class (Node-API wrappers use single inheritance).
 * @param {XNode} cls */
function baseOf(cls) {
    const bases = cls.bases.map((b) => findClass(b) ?? findClass(splitTemplate(b).name));
    return bases.find((c) => c && c !== cls);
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
        return { kind: "vector", elem: tsType(args[0]) };
    }
    if (name === "std::map") {
        return { kind: "map", key: tsType(args[0]), value: tsType(args[1]) };
    }
    return undefined;
}

const lines = [];
const emit = (/** @type {string} */ s = "") => lines.push(s);

emit("// Generated by bindings/node/scripts/generate-types.mjs from the SWIG parse tree.");
emit("// Do not edit: changes are overwritten when the bindings are rebuilt.");
// REUSE-IgnoreStart (written to the generated file, not the license of this one)
emit("// SPDX-License-Identifier: LGPL-3.0-or-later");
// REUSE-IgnoreEnd
emit("/* eslint-disable */");
emit(`import { native } from ${JSON.stringify(loaderPath)};`);
emit("import { makeMapIterable, makeVectorIterable } from \"./iterable\";");
emit("");
emit("const n: any = native;");
emit("");
emit("/** An opaque wrapped C++ pointer (a type that has no dedicated JS class). */");
emit("export interface SwigObject {");
emit("    toString(): string;");
emit("}");
emit("");

/**
 * @typedef {{sig: string, key: string, hiddenFrom?: string}} Overload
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
            (isStatic ? info.stat : info.inst).push(`    ${ro}${jsName(name)}: ${tsType(m.attrs.type)};`);
        } else if (m.attrs.kind === "function") {
            const sig = `${jsName(name)}(${paramList(m.parms)}): ${returnType(m)}`;
            if (isStatic) {
                info.stat.push(`    ${sig};`);
            } else {
                if (!info.methods.has(name)) {
                    info.methods.set(name, []);
                }
                const list = /** @type {Overload[]} */ (info.methods.get(name));
                const key = m.parms.filter((p) => p.type !== "void").map((p) => tsType(p.type)).join(",");
                if (!list.some((o) => o.key === key)) {
                    list.push({ sig, key });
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
/** @param {ClassInfo} info @param {string} name @param {string} owner @param {Overload} o */
function hideOverload(info, name, owner, o) {
    const where = o.hiddenFrom ?? owner;
    if (!o.hiddenFrom) {
        process.stderr.write(`generate-types: ${info.js}.${name} hides ${where}.${o.sig}` +
            " (declared @deprecated; add an %extend in openshot.i to make it callable)\n");
    }
    return { ...o, hiddenFrom: where };
}

/** A method's own overloads, then any inherited ones that they hide.
 * @param {ClassInfo} info @param {string} name @param {Overload[]} own
 * @param {{owner: string, overloads: Overload[]}|undefined} prev */
function mergeOverloads(info, name, own, prev) {
    if (!prev) {
        return [...own];
    }
    const hidden = prev.overloads.filter((o) => !own.some((x) => x.key === o.key));
    return [...own, ...hidden.map((o) => hideOverload(info, name, prev.owner, o))];
}

/** @param {ClassInfo} info @returns {Map<string, {owner: string, overloads: Overload[]}>} */
function inheritedMethods(info) {
    const baseInfo = info.base ? infos.get(info.base.attrs.sym_name) : undefined;
    return baseInfo ? effective(baseInfo) : new Map();
}

/** @param {ClassInfo} info @returns {Map<string, {owner: string, overloads: Overload[]}>} */
function effective(info) {
    if (info.effective) {
        return info.effective;
    }
    const inherited = inheritedMethods(info);
    const eff = new Map(inherited);
    for (const [name, own] of info.methods) {
        eff.set(name, { owner: info.js, overloads: mergeOverloads(info, name, own, inherited.get(name)) });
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
for (const { name, node: g } of globals) {
    if (!name || isIgnored(g) || !g.attrs.wrap_name) {
        continue;
    }
    if (g.tag === "cdecl" && g.attrs.kind === "function") {
        if (!fnOverloads.has(name)) {
            fnOverloads.set(name, []);
        }
        fnOverloads.get(name).push(`(${paramList(g.parms)}): ${returnType(g)}`);
    } else if (g.tag === "cdecl" && g.attrs.kind === "variable") {
        consts.push({ name, type: tsType(g.attrs.type), mutable: g.attrs.feature_immutable !== "1" });
    } else {
        consts.push({ name, type: tsType(g.attrs.type ?? "int"), mutable: false });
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
