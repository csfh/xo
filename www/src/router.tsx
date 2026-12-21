import { RiCloseLine, RiMenuLine } from "@remixicon/react";
import {
  createRootRoute,
  createRoute,
  createRouter,
  Link,
  Outlet,
  useLocation,
} from "@tanstack/react-router";
import { AnimatePresence, motion } from "motion/react";
import {
  createContext,
  useContext,
  useEffect,
  useLayoutEffect,
  useMemo,
  useRef,
  useState,
} from "react";
import { HomePage } from "./app";
import { CtaLink } from "./components/cta-link";
import { DocsSearch } from "./components/docs-search";
import { Logo } from "./components/logo";
import { XoCode } from "./components/xo-code";
import {
  docsNavigation,
  docsPageByPath,
  docsPages,
  headingId,
  type DocsBlock,
  type DocsPage,
} from "./docs/content";
import {
  footerBlurb,
  footerLinkGroups,
  installCta,
  primaryNav,
  primaryNavItemIsActive,
} from "./docs/site";
import { InstallPage } from "./install";

type DocsPageMeta = {
  category: string;
  title: string;
  headings: string[];
};

const defaultDocsMeta: DocsPageMeta = {
  category: docsPages[0].category,
  title: docsPages[0].title,
  headings: docsPages[0].sections.map((s) => s.title),
};

const DocsLayoutContext = createContext<{ setMeta: (meta: DocsPageMeta) => void } | null>(null);

function isDocsPath(pathname: string): boolean {
  return pathname === "/docs" || pathname.startsWith("/docs/");
}

function DocsNavigationList({ onNavigate, pathname }: { onNavigate?: () => void; pathname: string }) {
  const railRef = useRef<HTMLDivElement | null>(null);
  const itemRefs = useRef<Record<string, HTMLLIElement | null>>({});
  const [trainY, setTrainY] = useState(0);

  const activeKey = useMemo(() => {
    for (const group of docsNavigation) {
      for (const link of group.links) {
        if (pathname === link.to) return link.to;
      }
    }
    return null;
  }, [pathname]);

  useLayoutEffect(() => {
    let raf = 0;
    function update() {
      const rail = railRef.current;
      const item = activeKey ? itemRefs.current[activeKey] : null;
      if (!rail || !item) {
        setTrainY(0);
        return;
      }
      const railRect = rail.getBoundingClientRect();
      const itemRect = item.getBoundingClientRect();
      setTrainY(itemRect.top - railRect.top + itemRect.height / 2 - 9);
    }
    function schedule() {
      window.cancelAnimationFrame(raf);
      raf = window.requestAnimationFrame(update);
    }
    schedule();
    window.addEventListener("resize", schedule);
    return () => {
      window.cancelAnimationFrame(raf);
      window.removeEventListener("resize", schedule);
    };
  }, [activeKey, pathname]);

  return (
    <div className="relative pl-6" ref={railRef}>
      <span aria-hidden="true" className="absolute bottom-0 left-0 top-0 w-px bg-slate-200" />
      {activeKey ? (
        <motion.span
          aria-hidden="true"
          animate={{ y: trainY }}
          className="docs-primary-nav-train docs-logo-gradient-rail absolute left-[-1px] top-0 h-[18px] w-[3px] rounded-full"
          initial={false}
          transition={{ duration: 0.16, ease: "easeOut" }}
        />
      ) : null}
      <div className="space-y-8">
        {docsNavigation.map((group) => (
          <section key={group.title}>
            <h2 className="text-sm font-semibold leading-6 text-slate-950">{group.title}</h2>
            <ul className="mt-3 space-y-3">
              {group.links.map((link) => {
                const active = pathname === link.to;
                return (
                  <li
                    key={link.to}
                    ref={(el) => {
                      itemRefs.current[link.to] = el;
                    }}
                  >
                    <Link
                      className={
                        active
                          ? "text-sm font-semibold leading-6 text-slate-950"
                          : "text-sm leading-6 text-slate-500 transition hover:text-slate-950"
                      }
                      onClick={onNavigate}
                      to={link.to as "/"}
                    >
                      {link.label}
                    </Link>
                  </li>
                );
              })}
            </ul>
          </section>
        ))}
      </div>
    </div>
  );
}

function Topbar() {
  const location = useLocation();
  const [isMenuOpen, setIsMenuOpen] = useState(false);
  const onDocs = isDocsPath(location.pathname);

  useEffect(() => {
    setIsMenuOpen(false);
  }, [location.pathname]);

  useEffect(() => {
    if (!isMenuOpen) return;
    const prev = document.body.style.overflow;
    document.body.style.overflow = "hidden";
    const onKey = (e: KeyboardEvent) => {
      if (e.key === "Escape") setIsMenuOpen(false);
    };
    window.addEventListener("keydown", onKey);
    return () => {
      document.body.style.overflow = prev;
      window.removeEventListener("keydown", onKey);
    };
  }, [isMenuOpen]);

  return (
    <>
      <header className="fixed inset-x-0 top-0 z-50 border-b border-slate-200/70 bg-white/88 px-5 shadow-2xs backdrop-blur-xl sm:px-6">
        <div className="mx-auto flex h-20 w-full max-w-7xl items-center justify-between gap-4 md:grid md:grid-cols-[auto_1fr_auto] md:gap-6 lg:grid-cols-[220px_minmax(0,720px)_minmax(220px,auto)] lg:gap-12">
          <Link
            aria-label="xo home"
            className="block w-16 shrink-0 opacity-90 transition hover:opacity-100 lg:w-20"
            to="/"
          >
            <img alt="xo" className="h-8 w-full" src="/logo.svg" />
          </Link>
          <nav
            aria-label="Primary navigation"
            className="hidden items-center justify-start gap-7 text-sm font-semibold text-slate-500 md:flex lg:gap-8"
          >
            {primaryNav.map((item) => (
              <Link
                key={item.to}
                className={
                  primaryNavItemIsActive(item.to, location.pathname)
                    ? "text-slate-950"
                    : "transition hover:text-violet-700"
                }
                to={item.to as "/"}
              >
                {item.label}
              </Link>
            ))}
          </nav>
          <div className="flex items-center justify-end gap-2 sm:gap-3">
            <span className="hidden xl:inline-flex">
              <DocsSearch />
            </span>
            <span className="hidden md:inline-flex xl:hidden">
              <DocsSearch iconOnly />
            </span>
            <span className="inline-flex md:hidden">
              <DocsSearch iconOnly />
            </span>
            <CtaLink compact to="/install">
              Install
            </CtaLink>
            <button
              aria-expanded={isMenuOpen}
              aria-label={isMenuOpen ? "Close menu" : "Open menu"}
              className={
                onDocs
                  ? "inline-flex size-10 items-center justify-center rounded-lg border border-slate-200 bg-white text-slate-600 transition hover:border-violet-300 hover:text-violet-700 lg:hidden"
                  : "inline-flex size-10 items-center justify-center rounded-lg border border-slate-200 bg-white text-slate-600 transition hover:border-violet-300 hover:text-violet-700 md:hidden"
              }
              onClick={() => setIsMenuOpen((v) => !v)}
              type="button"
            >
              {isMenuOpen ? <RiCloseLine size={20} /> : <RiMenuLine size={20} />}
            </button>
          </div>
        </div>
      </header>

      <AnimatePresence>
        {isMenuOpen ? (
          <motion.div
            animate={{ opacity: 1, y: 0 }}
            aria-label="Site menu"
            aria-modal="true"
            className="fixed inset-0 z-[60] overflow-y-auto bg-white lg:hidden"
            exit={{ opacity: 0, y: -8 }}
            initial={{ opacity: 0, y: -8 }}
            role="dialog"
            transition={{ duration: 0.16, ease: "easeOut" }}
          >
            <div className="flex h-20 items-center justify-between border-b border-slate-200 px-5">
              <Link
                aria-label="xo home"
                className="block w-16 opacity-90"
                onClick={() => setIsMenuOpen(false)}
                to="/"
              >
                <img alt="xo" className="h-8 w-full" src="/logo.svg" />
              </Link>
              <button
                aria-label="Close menu"
                className="inline-flex size-10 items-center justify-center rounded-lg border border-slate-200 text-slate-600"
                onClick={() => setIsMenuOpen(false)}
                type="button"
              >
                <RiCloseLine size={20} />
              </button>
            </div>
            <div className="mx-auto flex w-full max-w-lg flex-col px-5 pb-10 pt-6">
              <DocsSearch fullWidth onNavigate={() => setIsMenuOpen(false)} />
              <nav className="mt-6 border-t border-slate-200">
                {[...primaryNav, installCta].map(({ label, to }) => (
                  <Link
                    key={to}
                    className="flex items-center justify-between border-b border-slate-200 py-5 font-display text-2xl font-bold tracking-tight text-slate-950 transition hover:text-violet-700"
                    onClick={() => setIsMenuOpen(false)}
                    to={to as "/"}
                  >
                    {label}
                    <span className="text-lg font-normal text-slate-400" aria-hidden="true">
                      →
                    </span>
                  </Link>
                ))}
              </nav>
              {onDocs ? (
                <div className="mt-10 border-t border-slate-200 pt-8">
                  <p className="text-xs font-semibold uppercase tracking-wide text-slate-400">
                    Sections
                  </p>
                  <div className="mt-5">
                    <DocsNavigationList
                      onNavigate={() => setIsMenuOpen(false)}
                      pathname={location.pathname}
                    />
                  </div>
                </div>
              ) : null}
            </div>
          </motion.div>
        ) : null}
      </AnimatePresence>
    </>
  );
}

function SiteFooter() {
  return (
    <footer className="overflow-hidden border-t border-slate-200 bg-white px-6 pt-24 text-slate-600">
      <div className="mx-auto grid w-full max-w-7xl gap-14 lg:grid-cols-[minmax(0,360px)_1fr]">
        <section>
          <p className="max-w-sm text-xl font-semibold leading-8 text-slate-950">xo</p>
          <p className="mt-5 max-w-sm text-sm leading-6 text-slate-500">{footerBlurb}</p>
          <p className="mt-10 text-sm text-slate-400">© 2026 Christoffer Hallas</p>
        </section>

        <nav aria-label="Footer navigation" className="grid gap-10 sm:grid-cols-3">
          {footerLinkGroups.map((group) => (
            <section key={group.title}>
              <h2 className="text-sm font-semibold text-slate-950">{group.title}</h2>
              <ul className="mt-6 flex flex-col gap-4">
                {group.links.map((link) => (
                  <li key={link.label}>
                    {link.href.startsWith("http") ? (
                      <a
                        className="text-sm text-slate-500 transition hover:text-slate-950"
                        href={link.href}
                        rel="noreferrer"
                        target="_blank"
                      >
                        {link.label}
                      </a>
                    ) : (
                      <Link
                        className="text-sm text-slate-500 transition hover:text-slate-950"
                        to={link.href as "/"}
                      >
                        {link.label}
                      </Link>
                    )}
                  </li>
                ))}
              </ul>
            </section>
          ))}
        </nav>
      </div>

      <div className="mx-auto mt-32 flex w-full max-w-7xl justify-end pb-10">
        <div className="w-full max-w-md opacity-90">
          <Logo />
        </div>
      </div>
    </footer>
  );
}

function DocsLayout() {
  const location = useLocation();
  const [meta, setMeta] = useState<DocsPageMeta>(defaultDocsMeta);
  const ctx = useMemo(() => ({ setMeta }), []);
  const { category, title, headings } = meta;
  const [activeHeading, setActiveHeading] = useState(headings[0] ?? "");
  const railRef = useRef<HTMLDivElement | null>(null);
  const itemRefs = useRef<Record<string, HTMLLIElement | null>>({});
  const [trainY, setTrainY] = useState(0);

  useEffect(() => {
    let raf = 0;
    function update() {
      const next =
        headings.findLast((h) => {
          const el = document.getElementById(headingId(h));
          return el ? el.getBoundingClientRect().top <= 160 : false;
        }) ??
        headings[0] ??
        "";
      setActiveHeading(next);
    }
    function schedule() {
      window.cancelAnimationFrame(raf);
      raf = window.requestAnimationFrame(update);
    }
    setActiveHeading(headings[0] ?? "");
    schedule();
    window.addEventListener("scroll", schedule, { passive: true });
    window.addEventListener("resize", schedule);
    return () => {
      window.cancelAnimationFrame(raf);
      window.removeEventListener("scroll", schedule);
      window.removeEventListener("resize", schedule);
    };
  }, [headings]);

  useLayoutEffect(() => {
    let raf = 0;
    function update() {
      const rail = railRef.current;
      const item = itemRefs.current[activeHeading];
      if (!rail || !item) {
        setTrainY(0);
        return;
      }
      const railRect = rail.getBoundingClientRect();
      const itemRect = item.getBoundingClientRect();
      setTrainY(itemRect.top - railRect.top + itemRect.height / 2 - 9);
    }
    function schedule() {
      window.cancelAnimationFrame(raf);
      raf = window.requestAnimationFrame(update);
    }
    schedule();
    window.addEventListener("resize", schedule);
    return () => {
      window.cancelAnimationFrame(raf);
      window.removeEventListener("resize", schedule);
    };
  }, [activeHeading, headings]);

  return (
    <main className="min-h-screen bg-white px-6 pb-24 pt-28 text-slate-950 lg:pt-32">
      <div className="mx-auto grid w-full max-w-7xl grid-cols-1 gap-12 lg:grid-cols-[220px_minmax(0,720px)] xl:grid-cols-[220px_minmax(0,720px)_220px]">
        <aside className="hidden lg:block">
          <nav
            aria-label="Documentation sections"
            className="scrollbar-nice sticky top-32 max-h-[calc(100vh-12rem)] overflow-y-auto pr-2"
          >
            <DocsNavigationList pathname={location.pathname} />
          </nav>
        </aside>

        <DocsLayoutContext.Provider value={ctx}>
          <article className="max-w-none">
            <p className="text-sm font-semibold text-slate-500">{category}</p>
            <h1 className="mt-4 font-display text-4xl font-bold tracking-tight text-slate-950 sm:text-5xl">
              {title}
            </h1>
            <Outlet />
          </article>
        </DocsLayoutContext.Provider>

        <aside className="hidden xl:block">
          <nav aria-label="On this page" className="sticky top-32">
            <h2 className="text-xs font-semibold uppercase tracking-wide text-slate-400">
              On this page
            </h2>
            <div className="relative mt-5 pl-6" ref={railRef}>
              <span aria-hidden="true" className="absolute bottom-0 left-0 top-0 w-px bg-slate-200" />
              <motion.span
                aria-hidden="true"
                animate={{ y: trainY }}
                className="docs-on-this-page-train docs-logo-gradient-rail absolute left-[-1px] top-0 h-[18px] w-[3px] rounded-full"
                transition={{ duration: 0.16, ease: "easeOut" }}
              />
              <ul className="docs-on-this-page-links space-y-3">
                {headings.map((h) => (
                  <li
                    key={h}
                    ref={(el) => {
                      itemRefs.current[h] = el;
                    }}
                  >
                    <a
                      className={
                        activeHeading === h
                          ? "text-sm font-semibold leading-6 text-slate-950 transition"
                          : "text-sm leading-6 text-slate-500 transition hover:text-slate-950"
                      }
                      href={`#${headingId(h)}`}
                      onClick={(e) => {
                        if (e.metaKey || e.ctrlKey || e.shiftKey || e.altKey) return;
                        e.preventDefault();
                        const el = document.getElementById(headingId(h));
                        if (!el) return;
                        window.history.pushState(null, "", `#${headingId(h)}`);
                        window.scrollTo({
                          behavior: "smooth",
                          top: el.getBoundingClientRect().top + window.scrollY - 112,
                        });
                      }}
                    >
                      {h}
                    </a>
                  </li>
                ))}
              </ul>
            </div>
          </nav>
        </aside>
      </div>
    </main>
  );
}

function renderBlock(block: DocsBlock, idx: number) {
  if (block.kind === "p") {
    return (
      <p key={idx} className="mt-5 text-pretty text-base leading-7 text-slate-600 sm:text-lg sm:leading-8">
        {block.text}
      </p>
    );
  }
  if (block.kind === "code") {
    return <XoCode key={idx} code={block.code} language={block.language ?? "xo"} variant="block" />;
  }
  return (
    <ul key={idx} className="mt-6 space-y-3 text-base leading-7 text-slate-600">
      {block.items.map((item) => (
        <li key={item.term} className="flex flex-col gap-1 sm:flex-row sm:gap-3">
          <code className="w-fit shrink-0 rounded bg-slate-100 px-2 py-0.5 font-mono text-sm font-semibold text-slate-900">
            {item.term}
          </code>
          <span>{item.text}</span>
        </li>
      ))}
    </ul>
  );
}

function DocsPageView({ page }: { page: DocsPage }) {
  const layout = useContext(DocsLayoutContext);
  const headings = useMemo(() => page.sections.map((s) => s.title), [page.sections]);

  useLayoutEffect(() => {
    layout?.setMeta({ category: page.category, title: page.title, headings });
  }, [headings, layout, page.category, page.title]);

  const idx = docsPages.findIndex((p) => p.path === page.path);
  const prev = idx > 0 ? docsPages[idx - 1] : null;
  const next = idx >= 0 && idx + 1 < docsPages.length ? docsPages[idx + 1] : null;

  return (
    <>
      <p className="mt-6 text-pretty text-lg leading-8 text-slate-600">{page.summary}</p>
      {page.sections.map((section) => (
        <section key={section.title} className="mt-12 scroll-mt-28" id={headingId(section.title)}>
          <h2 className="font-display text-2xl font-bold tracking-tight text-slate-950">
            {section.title}
          </h2>
          {section.blocks.map(renderBlock)}
        </section>
      ))}
      <nav
        aria-label="Adjacent documentation pages"
        className="mt-16 flex items-center justify-between border-t border-slate-200 pt-8 text-sm font-semibold"
      >
        {prev ? (
          <Link className="text-slate-600 transition hover:text-violet-700" to={prev.path as "/"}>
            ← {prev.title}
          </Link>
        ) : (
          <span />
        )}
        {next ? (
          <Link className="text-slate-600 transition hover:text-violet-700" to={next.path as "/"}>
            {next.title} →
          </Link>
        ) : (
          <span />
        )}
      </nav>
    </>
  );
}

function NotFoundPage() {
  return (
    <main className="bg-white px-6 py-32 text-slate-950">
      <section className="mx-auto max-w-3xl">
        <p className="text-sm font-semibold uppercase tracking-[0.18em] text-slate-500">404</p>
        <h1 className="mt-4 font-display text-4xl font-bold sm:text-5xl">Page not found</h1>
        <p className="mt-5 text-lg leading-8 text-slate-600">
          That page does not exist or has moved.
        </p>
        <div className="mt-8 flex gap-3">
          <CtaLink to="/docs">Open docs</CtaLink>
          <CtaLink to="/" variant="secondary">
            Back home
          </CtaLink>
        </div>
      </section>
    </main>
  );
}

function requirePage(path: string): DocsPage {
  const page = docsPageByPath.get(path);
  if (!page) throw new Error(`Missing docs page: ${path}`);
  return page;
}

const rootRoute = createRootRoute({
  component: () => (
    <>
      <Topbar />
      <Outlet />
      <SiteFooter />
    </>
  ),
  notFoundComponent: NotFoundPage,
});

const indexRoute = createRoute({
  getParentRoute: () => rootRoute,
  path: "/",
  component: HomePage,
});

const installRoute = createRoute({
  getParentRoute: () => rootRoute,
  path: "/install",
  component: InstallPage,
});

const docsLayoutRoute = createRoute({
  getParentRoute: () => rootRoute,
  path: "/docs",
  component: DocsLayout,
});

const docsIndexRoute = createRoute({
  getParentRoute: () => docsLayoutRoute,
  path: "/",
  component: () => <DocsPageView page={requirePage("/docs")} />,
});

const docsSubRoutes = docsPages
  .filter((p) => p.path !== "/docs")
  .map((page) =>
    createRoute({
      getParentRoute: () => docsLayoutRoute,
      path: page.path.slice("/docs/".length),
      component: () => <DocsPageView page={requirePage(page.path)} />,
    }),
  );

const routeTree = rootRoute.addChildren([
  indexRoute,
  installRoute,
  docsLayoutRoute.addChildren([docsIndexRoute, ...docsSubRoutes]),
]);

export const router = createRouter({
  routeTree,
  scrollRestoration: true,
});

declare module "@tanstack/react-router" {
  interface Register {
    router: typeof router;
  }
}
