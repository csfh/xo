import { useMemo } from "react";
import { highlightXoHtml } from "../lib/xo-highlight";

type Props = {
  code: string;
  language?: "xo" | "shellscript" | string;
  variant?: "block" | "hero" | "inline-block";
  className?: string;
  "aria-label"?: string;
};

const VARIANT_WRAP: Record<NonNullable<Props["variant"]>, string> = {
  block: "mt-6 overflow-hidden rounded-lg border border-slate-200 bg-slate-50",
  hero: "overflow-hidden rounded-2xl border border-slate-200 bg-white",
  "inline-block": "overflow-x-auto bg-white",
};

const VARIANT_PRE: Record<NonNullable<Props["variant"]>, string> = {
  block: "xo-code overflow-x-auto px-5 py-5 font-mono text-sm leading-7 text-slate-800",
  hero: "xo-code overflow-x-auto px-5 py-5 font-mono text-sm leading-7 text-slate-900",
  "inline-block": "xo-code overflow-x-auto px-5 py-4 font-mono text-sm leading-7 text-slate-800",
};

export function XoCode({ code, language = "xo", variant = "block", className, "aria-label": ariaLabel }: Props) {
  const isXo = !language || language === "xo";
  const html = useMemo(() => (isXo ? highlightXoHtml(code) : null), [code, isXo]);

  return (
    <div className={className ?? VARIANT_WRAP[variant]} aria-label={ariaLabel}>
      <pre className={`${VARIANT_PRE[variant]} whitespace-pre`}>
        {html != null ? (
          <code className="xo-code-body block whitespace-pre" dangerouslySetInnerHTML={{ __html: html }} />
        ) : (
          <code className="xo-code-body block whitespace-pre">{code}</code>
        )}
      </pre>
    </div>
  );
}
