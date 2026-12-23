// SPDX-FileCopyrightText: 2026 OpenShot Studios, LLC
// SPDX-License-Identifier: LGPL-3.0-or-later

/**
 * Makes SWIG container classes iterable with `for...of` and spread.
 * Called by the generated openshot.ts for every wrapped std::vector / std::map.
 */

interface SizedVector<T> {
    size(): number;
    get(i: number): T;
}

interface StringMap {
    keys(): string[];
    get(key: string): string;
}

type Constructor = { prototype: object } | undefined;

const defineIterator = (ctor: Constructor, iterator: (this: never) => Iterator<unknown>): void => {
    if (!ctor || Symbol.iterator in ctor.prototype) return;
    Object.defineProperty(ctor.prototype, Symbol.iterator, {
        configurable: true,
        value: iterator,
        writable: true,
    });
};

/** Iterates `get(0) ... get(size() - 1)`. */
export const makeVectorIterable = (ctor: Constructor): void => {
    defineIterator(ctor, function* (this: SizedVector<unknown>): Generator<unknown> {
        const n = this.size();
        for (let i = 0; i < n; i++) yield this.get(i);
    });
};

/** Iterates `[key, value]` pairs. */
export const makeMapIterable = (ctor: Constructor): void => {
    defineIterator(ctor, function* (this: StringMap): Generator<[string, string]> {
        for (const key of this.keys()) yield [key, this.get(key)];
    });
};
