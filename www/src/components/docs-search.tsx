import { RiCloseLine, RiSearchLine } from "@remixicon/react";
import { useNavigate } from "@tanstack/react-router";
import MiniSearch from "minisearch";
import { useEffect, useMemo, useRef, useState } from "react";
import { docsPages } from "../docs/content";

type SearchDoc = {
  id: string;
  path: string;
  title: string;
  category: string;
  body: string;
};

type Props = {
  iconOnly?: boolean;
  fullWidth?: boolean;
  onNavigate?: () => void;
};

export function DocsSearch({ iconOnly = false, fullWidth = false, onNavigate }: Props) {
  const [open, setOpen] = useState(false);
  const [query, setQuery] = useState("");
  const inputRef = useRef<HTMLInputElement | null>(null);
  const navigate = useNavigate();

  const { index, byId } = useMemo(() => {
    const ms = new MiniSearch<SearchDoc>({
      fields: ["title", "category", "body"],
      storeFields: ["path", "title", "category", "body"],
      searchOptions: { prefix: true, fuzzy: 0.2 },
    });
    const map = new Map<string, SearchDoc>();
    const docs: SearchDoc[] = docsPages.map((page) => {
      const body = [
        page.summary,
        ...page.sections.flatMap((s) => [
          s.title,
          ...s.blocks.map((b) =>
            b.kind === "p"
              ? b.text
              : b.kind === "list"
                ? b.items.map((i) => `${i.term} ${i.text}`).join(" ")
                : b.code,
          ),
        ]),
      ].join(" ");
      const doc: SearchDoc = {
        id: page.path,
        path: page.path,
        title: page.title,
        category: page.category,
        body,
      };
      map.set(doc.id, doc);
      return doc;
    });
    ms.addAll(docs);
    return { index: ms, byId: map };
  }, []);

  const results = useMemo(() => {
    const trimmed = query.trim();
    if (!trimmed) {
      return docsPages.slice(0, 8).map((p) => ({
        path: p.path,
        title: p.title,
        category: p.category,
        summary: p.summary,
      }));
    }
    return index.search(trimmed).slice(0, 8).map((hit) => {
      const doc = byId.get(String(hit.id));
      const page = docsPages.find((p) => p.path === doc?.path);
      return {
        path: doc?.path ?? "/docs",
        title: doc?.title ?? "",
        category: doc?.category ?? "",
        summary: page?.summary ?? "",
      };
    });
  }, [byId, index, query]);

  useEffect(() => {
    function onKey(e: KeyboardEvent) {
      if ((e.metaKey || e.ctrlKey) && e.key.toLowerCase() === "k") {
        e.preventDefault();
        setOpen((v) => !v);
      } else if (e.key === "Escape") {
        setOpen(false);
      }
    }
    window.addEventListener("keydown", onKey);
    return () => window.removeEventListener("keydown", onKey);
  }, []);

  useEffect(() => {
    if (open) {
      window.setTimeout(() => inputRef.current?.focus(), 0);
    } else {
      setQuery("");
    }
  }, [open]);

  function go(path: string) {
    setOpen(false);
    onNavigate?.();
    void navigate({ to: path as "/" });
  }

  return (
    <>
      <button
        type="button"
        onClick={() => setOpen(true)}
        aria-label="Search documentation"
        className={
          iconOnly
            ? "inline-flex size-10 items-center justify-center rounded-lg border border-slate-200 bg-white text-slate-500 transition hover:border-violet-300 hover:text-violet-700"
            : fullWidth
              ? "flex w-full items-center gap-2 rounded-lg border border-slate-200 bg-slate-50 px-3 py-2.5 text-sm text-slate-500 transition hover:border-violet-300"
              : "inline-flex items-center gap-2 rounded-lg border border-slate-200 bg-slate-50 px-3 py-1.5 text-sm text-slate-500 transition hover:border-violet-300 hover:text-slate-800"
        }
      >
        <RiSearchLine size={16} />
        {!iconOnly ? (
          <>
            <span className="flex-1 text-left">Search docs…</span>
            <kbd className="rounded border border-slate-200 bg-white px-1.5 py-0.5 font-mono text-[10px] font-semibold text-slate-400">
              ⌘K
            </kbd>
          </>
        ) : null}
      </button>

      {open ? (
        <div
          className="fixed inset-0 z-[80] flex items-start justify-center bg-slate-950/30 px-4 pt-20 backdrop-blur-xs"
          onClick={() => setOpen(false)}
          role="dialog"
          aria-modal="true"
          aria-label="Search documentation"
        >
          <div
            className="w-full max-w-xl overflow-hidden rounded-2xl border border-slate-200 bg-white shadow-xl"
            onClick={(e) => e.stopPropagation()}
          >
            <div className="flex items-center gap-3 border-b border-slate-200 px-4 py-3">
              <RiSearchLine className="text-slate-400" size={18} />
              <input
                ref={inputRef}
                value={query}
                onChange={(e) => setQuery(e.target.value)}
                placeholder="Search xo docs…"
                className="w-full bg-transparent text-sm text-slate-950 outline-none placeholder:text-slate-400"
              />
              <button
                type="button"
                aria-label="Close search"
                onClick={() => setOpen(false)}
                className="rounded-md p-1 text-slate-400 transition hover:bg-slate-100 hover:text-slate-700"
              >
                <RiCloseLine size={18} />
              </button>
            </div>
            <ul className="max-h-96 overflow-y-auto p-2">
              {results.length === 0 ? (
                <li className="px-3 py-6 text-center text-sm text-slate-500">No matching pages.</li>
              ) : (
                results.map((item) => (
                  <li key={item.path}>
                    <button
                      type="button"
                      onClick={() => go(item.path)}
                      className="flex w-full flex-col rounded-lg px-3 py-2.5 text-left transition hover:bg-violet-50"
                    >
                      <span className="flex items-center gap-2 text-sm font-semibold text-slate-950">
                        {item.title}
                        <span className="rounded bg-slate-100 px-1.5 py-0.5 text-[10px] font-semibold uppercase tracking-wide text-slate-500">
                          {item.category}
                        </span>
                      </span>
                      <span className="mt-0.5 line-clamp-1 text-xs text-slate-500">
                        {item.summary}
                      </span>
                    </button>
                  </li>
                ))
              )}
            </ul>
          </div>
        </div>
      ) : null}
    </>
  );
}
