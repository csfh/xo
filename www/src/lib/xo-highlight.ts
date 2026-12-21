function escapeHtml(text: string): string {
  return text
    .replaceAll("&", "&amp;")
    .replaceAll("<", "&lt;")
    .replaceAll(">", "&gt;");
}

function span(cls: string, text: string): string {
  return `<span class="tok-${cls}">${escapeHtml(text)}</span>`;
}

function isIdentStart(ch: string): boolean {
  return (ch >= "a" && ch <= "z") || (ch >= "A" && ch <= "Z") || ch === "_";
}

function isIdentPart(ch: string): boolean {
  return isIdentStart(ch) || (ch >= "0" && ch <= "9");
}

function isDigit(ch: string): boolean {
  return ch >= "0" && ch <= "9";
}

const LEADERS = new Set(["$", "~", "#", "%", "@", "?", ":", "*", "|", "^", "!", "<", ">", "/", "\\"]);
const WIDTH_TAGS = new Set([
  "i8",
  "i16",
  "i32",
  "i64",
  "ui8",
  "ui16",
  "ui32",
  "ui64",
  "byte",
  "f32",
  "f64",
]);

function highlightExprLine(line: string, start: number, end: number): string {
  let out = "";
  let i = start;
  while (i < end) {
    const ch = line[i];

    // Comments
    if (ch === ";") {
      out += span("comment", line.slice(i, end));
      break;
    }

    // Single-quoted plain strings
    if (ch === "'") {
      let j = i + 1;
      while (j < end && line[j] !== "'") {
        if (line[j] === "\\" && j + 1 < end) j += 2;
        else j++;
      }
      if (j < end) j++;
      out += span("string", line.slice(i, j));
      i = j;
      continue;
    }

    // Double-quoted interpolated strings
    if (ch === '"') {
      let j = i + 1;
      out += span("string", '"');
      let seg = j;
      while (j < end && line[j] !== '"') {
        if (line[j] === "\\" && j + 1 < end) {
          j += 2;
          continue;
        }
        if (line[j] === "{") {
          if (j > seg) out += span("string", line.slice(seg, j));
          let depth = 1;
          let k = j + 1;
          while (k < end && depth > 0) {
            if (line[k] === "{") depth++;
            else if (line[k] === "}") depth--;
            if (depth > 0) k++;
          }
          out += span("punctuation", "{");
          out += highlightExprLine(line, j + 1, k);
          if (k < end) {
            out += span("punctuation", "}");
            k++;
          }
          j = k;
          seg = j;
          continue;
        }
        j++;
      }
      if (j > seg) out += span("string", line.slice(seg, j));
      if (j < end && line[j] === '"') {
        out += span("string", '"');
        j++;
      }
      i = j;
      continue;
    }

    // Width tags like <f64> or <i32>
    if (ch === "<") {
      let k = i + 1;
      while (k < end && isIdentPart(line[k])) k++;
      const tag = line.slice(i + 1, k);
      if (k < end && line[k] === ">" && WIDTH_TAGS.has(tag)) {
        out += span("punctuation", "<") + span("type", tag) + span("punctuation", ">");
        i = k + 1;
        continue;
      }
    }

    // Numbers
    if (isDigit(ch)) {
      let j = i + 1;
      while (j < end && (isDigit(line[j]) || line[j] === "_")) j++;
      if (j + 1 < end && line[j] === "." && isDigit(line[j + 1])) {
        j += 2;
        while (j < end && (isDigit(line[j]) || line[j] === "_")) j++;
      }
      out += span("number", line.slice(i, j));
      i = j;
      continue;
    }

    // Identifiers, calls, fields, bool literal `_`
    if (isIdentStart(ch)) {
      let j = i + 1;
      while (j < end && isIdentPart(line[j])) j++;
      const word = line.slice(i, j);
      const prev = i > start ? line[i - 1] : "";
      const next = j < end ? line[j] : "";
      if (word === "_" && (prev === " " || prev === "(" || prev === "," || prev === "{" || prev === "[")) {
        out += span("constant-builtin", word);
      } else if (next === "(") {
        out += span("function", word);
      } else if (next === ".") {
        out += span("namespace", word);
      } else if (prev === ".") {
        out += span("property", word);
      } else if (next === "{") {
        out += span("type", word);
      } else {
        out += span("variable", word);
      }
      i = j;
      continue;
    }

    // Punctuation
    if ("{}[](),.".includes(ch)) {
      out += span("punctuation", ch);
      i++;
      continue;
    }

    // Boolean true literal `|` when not a line leader
    if (ch === "|" && (line[i + 1] === undefined || line[i + 1] === ")" || line[i + 1] === "," || line[i + 1] === " " || line[i + 1] === "]") && line.slice(i, i + 2) !== "||") {
      out += span("constant-builtin", "|");
      i++;
      continue;
    }

    // Multi-char operators
    const two = line.slice(i, i + 2);
    if (["==", "!=", "<=", ">=", "&&", "||", ".."].includes(two)) {
      out += span("operator", two);
      i += 2;
      continue;
    }

    if ("+-*/%=<>!&|".includes(ch)) {
      out += span("operator", ch);
      i++;
      continue;
    }

    out += escapeHtml(ch);
    i++;
  }
  return out;
}

/** Lightweight syntax highlighter for xo using the csfh/echo `.tok-*` palette. */
export function highlightXoHtml(code: string): string {
  return code
    .split("\n")
    .map((line) => {
      let i = 0;
      while (i < line.length && (line[i] === " " || line[i] === "\t")) i++;
      const indent = escapeHtml(line.slice(0, i));
      if (i >= line.length) return indent;
      if (line[i] === ";") {
        return indent + span("comment", line.slice(i));
      }
      // Import line `/ std/io`
      if (line[i] === "/") {
        return indent + span("keyword", "/") + span("namespace", line.slice(i + 1));
      }
      // Shape decl `% name {` or extension `@ name {`
      if (line[i] === "%" || line[i] === "@") {
        const leader = line[i];
        let j = i + 1;
        while (j < line.length && line[j] === " ") j++;
        const sp = escapeHtml(line.slice(i + 1, j));
        let k = j;
        while (k < line.length && isIdentPart(line[k])) k++;
        const name = line.slice(j, k);
        return indent + span("keyword", leader) + sp + span("type", name) + highlightExprLine(line, k, line.length);
      }
      if (LEADERS.has(line[i]) && (i + 1 === line.length || line[i + 1] === " ")) {
        return indent + span("keyword", line[i]) + highlightExprLine(line, i + 1, line.length);
      }
      return indent + highlightExprLine(line, i, line.length);
    })
    .join("\n");
}
