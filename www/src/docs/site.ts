export type SiteNavItem = {
  label: string;
  to: string;
};

export type SiteLink = {
  title: string;
  to: string;
  description: string;
};

export type HomeHighlight = {
  title: string;
  text: string;
  to: string;
};

export type HomeExample = {
  caption: string;
  note: string;
  code: string;
  output: string;
};

export type FooterLink = {
  label: string;
  href: string;
};

export type FooterLinkGroup = {
  title: string;
  links: FooterLink[];
};

export const primaryNav: SiteNavItem[] = [
  { label: "Docs", to: "/docs" },
  { label: "Idiomatic", to: "/docs/idiomatic" },
  { label: "Toolchain", to: "/docs/toolchain" },
];

export const installCta: SiteNavItem = { label: "Install", to: "/install" };

export const footerLinkGroups: FooterLinkGroup[] = [
  {
    title: "Learn",
    links: [
      { label: "Install", href: "/install" },
      { label: "Docs", href: "/docs" },
      { label: "Idiomatic xo", href: "/docs/idiomatic" },
      { label: "Toolchain", href: "/docs/toolchain" },
    ],
  },
  {
    title: "Language",
    links: [
      { label: "Leaders", href: "/docs/leaders" },
      { label: "Shapes", href: "/docs/shapes" },
      { label: "Closures", href: "/docs/closures" },
      { label: "Results & unions", href: "/docs/results-unions" },
    ],
  },
  {
    title: "Source",
    links: [{ label: "GitHub", href: "https://github.com/csfh/xo" }],
  },
];

export const footerBlurb =
  "xo is a small compiled language written in clean-room C23 with a single LLVM-C pipeline for JIT runs, live hot swap, and native binaries.";

export function primaryNavItemIsActive(to: string, pathname: string): boolean {
  if (to === "/docs") {
    return (
      pathname === "/docs" ||
      (pathname.startsWith("/docs/") &&
        !pathname.startsWith("/docs/idiomatic") &&
        !pathname.startsWith("/docs/toolchain"))
    );
  }
  return pathname === to || (to !== "/" && pathname.startsWith(`${to}/`));
}

export const homePage = {
  definition: "xo is a small compiled language with glyph-led statements.",
  lead: "A glyph opens each statement and names its role: $ binds, ~ changes, ? branches, * loops, ^ returns, ! fails. The compiler is clean-room C23 targeting one LLVM-C pipeline.",
  status:
    "Includes Julia-style specialization, region inference with refcount fallback, first-class closures, tagged unions, a BLAKE3 per-function cache, and live hot swapping with xo run --watch.",
  sampleCaption: "sum.xo",
  sample: `/ std/io

$ xs = [1, 2, 3, 4]
~ sum = 0
* x: xs {
  ~ sum = sum + x
}
io.print("sum={sum}")`,
  sampleOutput: "sum=10",
  highlights: [
    {
      title: "Glyph leaders",
      text: "The first character of a line names what the statement does, so blocks scan straight down the left edge.",
      to: "/docs/leaders",
    },
    {
      title: "Results & unions",
      text: "Return errors with !, mix shapes into canonical unboxed unions, and cover every case with exhaustive | matching.",
      to: "/docs/results-unions",
    },
    {
      title: "Closures",
      text: "Captures snapshot outer bindings by value. Direct higher-order calls stay specialized while dynamic slots erase to fn(...) -> R.",
      to: "/docs/closures",
    },
    {
      title: "One LLVM pipeline",
      text: "xo run executes via ORC LLJIT, xo build emits a native binary, and xo run --watch swaps changed functions live.",
      to: "/docs/toolchain",
    },
  ] satisfies HomeHighlight[],
  examplesTitle: "Programs and their output",
  examplesLead: "Runnable snippets checked against the current C23 compiler via xo run.",
  examples: [
    {
      caption: "results.xo",
      note: "half returns a value with ^ or an error with !. Match arms $ and ! handle each case exhaustively.",
      code: `/ std/io

$ half = (n) {
  ? n % 2 != 0 {
    ! 'odd'
  }
  ^ n / 2
}

$ show = (r) {
  | r {
    $ v {
      io.print(v)
    }
    ! e {
      io.print(e)
    }
  }
}

show(half(10))
show(half(7))`,
      output: "5\nodd",
    },
    {
      caption: "closures.xo",
      note: "make_adder returns a closure that captures n by value with an RC-managed environment.",
      code: `/ std/io

$ make_adder = (n) {
  ^ (x) {
    ^ x + n
  }
}

$ add5 = make_adder(5)
$ add10 = make_adder(10)
io.print("{add5(3)}, {add10(3)}")`,
      output: "8, 13",
    },
    {
      caption: "unions.xo",
      note: "% declares shapes. Returning two shapes produces union(circle, rect), matched with .field or subject narrowing.",
      code: `/ std/io

% circle {
  ~ r = 0.0
}

% rect {
  ~ w = 0.0
  ~ h = 0.0
}

$ make_shape = (flag) {
  ? flag {
    ^ circle{ r: 2.0 }
  }
  ^ rect{ w: 3.0, h: 4.0 }
}

$ area = (s) {
  | s {
    % circle {
      ^ 3.14 * .r * .r
    }
    % rect {
      ^ s.w * s.h
    }
  }
}

io.print(area(make_shape(|)))
io.print(area(make_shape(_)))`,
      output: "12.56\n12",
    },
  ] satisfies HomeExample[],
  links: [
    {
      title: "Docs",
      to: "/docs",
      description: "Core syntax, shapes, closures, tagged unions, and modules.",
    },
    {
      title: "Idiomatic xo",
      to: "/docs/idiomatic",
      description: "Naming, control flow, strings, and hot-swap loop conventions.",
    },
    {
      title: "Install",
      to: "/install",
      description: "Build xo from source with a C23 compiler and LLVM 23.",
    },
  ] satisfies SiteLink[],
};
