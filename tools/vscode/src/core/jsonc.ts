/**
 * Just enough of JSON with comments (launch.json) to change one element of
 * a top-level array in place: the rest of the text, comments and layout
 * included, stays as the user wrote it.
 */

export interface ArraySpan {
    /** Offset of "[" and of "]" */
    open: number;
    close: number;
    /** Each element: from its first character to just after its last */
    elements: Array<{ start: number; end: number }>;
}

/** The array of a top-level property ("configurations"), undefined when there is none or the text is not an object */
export function findTopLevelArray(text: string, key: string): ArraySpan | undefined {
    let depth = 0;
    let i = 0;
    let lastString: string | undefined;   // The last string at depth 1: a key when ":" follows
    let wantValue = false;                // After `"key":` at depth 1
    let span: ArraySpan | undefined;
    let elementStart = -1;
    let elementEnd = -1;
    const n = text.length;
    while (i < n) {
        const ch = text[i];
        // Comments and whitespace: skipped
        if (ch === '/' && text[i + 1] === '/') {
            const end = text.indexOf('\n', i);
            i = end < 0 ? n : end + 1;
            continue;
        }
        if (ch === '/' && text[i + 1] === '*') {
            const end = text.indexOf('*/', i + 2);
            i = end < 0 ? n : end + 2;
            continue;
        }
        if (/\s/.test(ch)) {
            i++;
            continue;
        }
        const inArray = span !== undefined && span.close < 0;
        const arrayDepth = 2;  // Root object 1, the array 2
        // An element of the array starts at its first significant character
        if (inArray && depth === arrayDepth && ch !== ',' && ch !== ']' && elementStart < 0) {
            elementStart = i;
        }
        if (ch === '"') {
            let j = i + 1;
            while (j < n && text[j] !== '"') {
                j += text[j] === '\\' ? 2 : 1;
            }
            if (depth === 1 && !inArray) {
                lastString = text.slice(i + 1, j);
            }
            i = j + 1;
            if (inArray && depth === arrayDepth) {
                elementEnd = i;
            }
            continue;
        }
        if (ch === ':' && depth === 1) {
            wantValue = lastString === key;
            i++;
            continue;
        }
        if (ch === '{' || ch === '[') {
            if (depth === 1 && wantValue && ch === '[' && !span) {
                span = { open: i, close: -1, elements: [] };
            }
            wantValue = false;
            depth++;
            i++;
            continue;
        }
        if (ch === '}' || ch === ']') {
            depth--;
            i++;
            if (inArray && depth === arrayDepth) {
                elementEnd = i;  // An object or array element ended
            } else if (inArray && depth === arrayDepth - 1) {
                // The array ended
                if (elementStart >= 0) {
                    span!.elements.push({ start: elementStart, end: elementEnd });
                }
                span!.close = i - 1;
                return span;
            }
            continue;
        }
        if (ch === ',') {
            if (inArray && depth === arrayDepth && elementStart >= 0) {
                span!.elements.push({ start: elementStart, end: elementEnd });
                elementStart = -1;
            }
            if (depth === 1) {
                wantValue = false;
            }
            i++;
            continue;
        }
        // Numbers, true / false / null
        let j = i;
        while (j < n && /[^\s,\]}/]/.test(text[j])) {
            j++;
        }
        if (inArray && depth === arrayDepth) {
            elementEnd = j;
        }
        if (depth === 1) {
            wantValue = false;
        }
        i = j;
    }
    return undefined;
}

/** Leading whitespace of the line an offset is on */
function lineIndent(text: string, offset: number): string {
    const lineStart = text.lastIndexOf('\n', offset - 1) + 1;
    return /^[ \t]*/.exec(text.slice(lineStart))![0];
}

/**
 * The text with element index replaced by value (index = elements.length:
 * added after the last one), laid out like the file's elements
 */
export function setArrayElement(text: string, span: ArraySpan, index: number, value: unknown): { start: number; end: number; text: string } {
    const keyIndent = lineIndent(text, span.open);
    const first = span.elements[0];
    const indent = first ? lineIndent(text, first.start) : keyIndent + (keyIndent.includes('\t') || !keyIndent ? '\t' : '    ');
    const unit = indent.startsWith(keyIndent) && indent.length > keyIndent.length ? indent.slice(keyIndent.length) : '\t';
    const json = JSON.stringify(value, null, unit).split('\n').join('\n' + indent);
    if (index < span.elements.length) {
        const element = span.elements[index];
        return { start: element.start, end: element.end, text: json };
    }
    const last = span.elements[span.elements.length - 1];
    if (last) {
        return { start: last.end, end: last.end, text: `,\n${indent}${json}` };
    }
    // An empty array: the element between the brackets
    return { start: span.open + 1, end: span.close, text: `\n${indent}${json}\n${keyIndent}` };
}

/** Past whitespace and comments */
function skipTrivia(text: string, i: number): number {
    const n = text.length;
    while (i < n) {
        if (/\s/.test(text[i])) {
            i++;
        } else if (text.startsWith('//', i)) {
            const end = text.indexOf('\n', i);
            i = end < 0 ? n : end + 1;
        } else if (text.startsWith('/*', i)) {
            const end = text.indexOf('*/', i + 2);
            i = end < 0 ? n : end + 2;
        } else {
            break;
        }
    }
    return i;
}

/** Just after the string starting at i */
function skipString(text: string, i: number): number {
    let j = i + 1;
    while (j < text.length && text[j] !== '"') {
        j += text[j] === '\\' ? 2 : 1;
    }
    return j + 1;
}

/** Just after the value starting at i */
function skipValue(text: string, i: number): number {
    if (text[i] === '"') {
        return skipString(text, i);
    }
    if (text[i] === '{' || text[i] === '[') {
        let depth = 0;
        let j = i;
        while (j < text.length) {
            j = skipTrivia(text, j);
            const ch = text[j];
            if (ch === '"') {
                j = skipString(text, j);
                continue;
            }
            if (ch === '{' || ch === '[') {
                depth++;
            } else if (ch === '}' || ch === ']') {
                depth--;
                if (depth === 0) {
                    return j + 1;
                }
            }
            j++;
        }
        return j;
    }
    let j = i;
    while (j < text.length && /[^\s,\]}/]/.test(text[j])) {
        j++;
    }
    return j;
}

interface Member {
    key: string;
    start: number;
    valueStart: number;
    valueEnd: number;
    /** Offset of the comma after it, -1 for none */
    comma: number;
}

/** The members of the object at open ("{"); undefined when it is not one this can read */
function objectMembers(text: string, open: number): Member[] | undefined {
    if (text[open] !== '{') {
        return undefined;
    }
    const members: Member[] = [];
    let i = skipTrivia(text, open + 1);
    while (i < text.length && text[i] !== '}') {
        if (text[i] !== '"') {
            return undefined;
        }
        const keyEnd = skipString(text, i);
        let key: string;
        try {
            key = JSON.parse(text.slice(i, keyEnd)) as string;
        } catch {
            return undefined;
        }
        const colon = skipTrivia(text, keyEnd);
        if (text[colon] !== ':') {
            return undefined;
        }
        const valueStart = skipTrivia(text, colon + 1);
        const valueEnd = skipValue(text, valueStart);
        let next = skipTrivia(text, valueEnd);
        let comma = -1;
        if (text[next] === ',') {
            comma = next;
            next = skipTrivia(text, next + 1);
        } else if (text[next] !== '}') {
            return undefined;
        }
        members.push({ key, start: i, valueStart, valueEnd, comma });
        i = next;
    }
    return text[i] === '}' ? members : undefined;
}

function splice(text: string, start: number, end: number, insert: string): string {
    return text.slice(0, start) + insert + text.slice(end);
}

/**
 * Element index (an object) changed from oldValue to value one property at
 * a time: what is not changed, comments inside it included, stays. Falls
 * back to replacing the element when it cannot be read.
 */
export function editArrayElement(text: string, span: ArraySpan, index: number, oldValue: unknown, value: unknown): { start: number; end: number; text: string } {
    const whole = () => setArrayElement(text, span, index, value);
    const element = span.elements[index];
    if (!element || !isObject(oldValue) || !isObject(value)) {
        return whole();
    }
    const open = element.start;
    let out = text;
    const members = () => objectMembers(out, open);
    const first = members();
    if (!first || !first.length) {
        return whole();
    }
    const objIndent = lineIndent(text, open);
    const indent = lineIndent(text, first[0].start);
    const unit = indent.startsWith(objIndent) && indent.length > objIndent.length ? indent.slice(objIndent.length) : '\t';
    const format = (v: unknown) => JSON.stringify(v, null, unit).split('\n').join('\n' + indent);
    const same = (a: unknown, b: unknown) => JSON.stringify(a) === JSON.stringify(b);
    // Changed values
    for (const key of Object.keys(value)) {
        const m = first.find(x => x.key === key);
        if (m && !same(oldValue[key], value[key])) {
            const now = members()?.find(x => x.key === key);
            if (!now) {
                return whole();
            }
            out = splice(out, now.valueStart, now.valueEnd, format(value[key]));
        }
    }
    // Gone
    for (const key of first.map(x => x.key).filter((k, i, all) => !(k in value) && all.indexOf(k) === i)) {
        const list = members();
        const at = list?.findIndex(x => x.key === key) ?? -1;
        if (!list || at < 0) {
            continue;  // Not in the file as it was read (a duplicate key, say)
        }
        const m = list[at];
        if (m.comma >= 0) {
            let start = m.start;
            let end = m.comma + 1;
            const lineStart = out.lastIndexOf('\n', start - 1) + 1;
            const rest = /^[ \t]*(\r?\n|$)/.exec(out.slice(end));
            if (/^[ \t]*$/.test(out.slice(lineStart, start)) && rest) {
                start = lineStart;  // The whole line
                end += rest[0].length;
            } else {
                end += /^[ \t]*/.exec(out.slice(end))![0].length;
            }
            out = splice(out, start, end, '');
        } else if (at > 0) {
            // The last one: its line (with a comment ending it), and the comma before it
            const lineStart = out.lastIndexOf('\n', m.start - 1) + 1;
            const comment = /^[ \t]*\/\/[^\n]*/.exec(out.slice(m.valueEnd));
            if (lineStart > list[at - 1].comma && /^[ \t]*$/.test(out.slice(lineStart, m.start))) {
                const end = m.valueEnd + (comment ? comment[0].length : 0);
                const from = out[lineStart - 2] === '\r' ? lineStart - 2 : lineStart - 1;
                out = splice(out, from, end, '');
                out = splice(out, list[at - 1].comma, list[at - 1].comma + 1, '');
            } else {
                out = splice(out, list[at - 1].comma, m.valueEnd, '');
            }
        } else {
            out = splice(out, m.start, m.valueEnd, '');
        }
    }
    // New
    for (const key of Object.keys(value).filter(k => !first.some(x => x.key === k))) {
        const list = members();
        if (!list) {
            return whole();
        }
        const member = `${JSON.stringify(key)}: ${format(value[key])}`;
        const last = list[list.length - 1];
        if (!last) {
            out = splice(out, open + 1, open + 1, `\n${indent}${member}`);
        } else if (last.comma >= 0) {
            // A trailing comma: kept so
            out = splice(out, last.comma + 1, last.comma + 1, `\n${indent}${member},`);
        } else {
            // After a comment ending its line, not before it
            const comment = /^[ \t]*\/\/[^\n]*/.exec(out.slice(last.valueEnd));
            const lineEnd = last.valueEnd + (comment ? comment[0].length : 0);
            out = splice(out, lineEnd, lineEnd, `\n${indent}${member}`);
            out = splice(out, last.valueEnd, last.valueEnd, ',');
        }
    }
    // The part that changed
    let start = 0;
    while (start < text.length && start < out.length && text[start] === out[start]) {
        start++;
    }
    let tail = 0;
    while (tail < text.length - start && tail < out.length - start && text[text.length - 1 - tail] === out[out.length - 1 - tail]) {
        tail++;
    }
    return { start, end: text.length - tail, text: out.slice(start, out.length - tail) };
}

function isObject(v: unknown): v is Record<string, unknown> {
    return typeof v === 'object' && v !== null && !Array.isArray(v);
}
