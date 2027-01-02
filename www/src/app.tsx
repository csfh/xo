import { Link } from "@tanstack/react-router";
import { Code } from "./components/code";
import { CtaLink } from "./components/cta-link";
import { InstallSnippet } from "./components/install-snippet";
import { Trace } from "./components/trace";
import { docsPageByPath } from "./docs/content";
import { features, proof, swap } from "./docs/site";
import { buildCommands } from "./install";

const BAND = "px-5 py-20 sm:px-8 lg:py-28";
const WIDE = "mx-auto w-full max-w-[77rem]";
const TITLE =
  "text-balance text-[clamp(2rem,4.6vw,3.25rem)] font-semibold leading-[1.05] tracking-[-0.035em]";

/* The modules, from the page about them. */
const modules =
  docsPageByPath
    .get("/docs/modules")
    ?.sections.flatMap((s) => s.blocks)
    .find((b) => b.kind === "list")?.items ?? [];

/* All signs, from the page about them. */
const signs =
  docsPageByPath
    .get("/docs/leaders")
    ?.sections.flatMap((s) => s.blocks)
    .flatMap((b) => (b.kind === "list" ? b.items : [])) ?? [];

export function HomePage() {
  return (
    <main>
      <section className="px-5 pb-20 pt-28 sm:px-8 lg:pb-28 lg:pt-32">
        <div
          className={`grid grid-cols-1 items-center gap-12 lg:grid-cols-[minmax(0,1fr)_minmax(0,1.05fr)] lg:gap-16 ${WIDE}`}
        >
          <div>
            <h1 className="text-balance text-[clamp(2.75rem,5.6vw,4.75rem)] font-semibold leading-[0.98] tracking-[-0.05em]">
              A small language that compiles to native code
            </h1>
            <p className="mt-6 max-w-[32rem] text-pretty text-lg leading-8 text-dim sm:text-xl sm:leading-8">
              Axon looks like a script. You write no types, the compiler finds them, and LLVM turns
              your functions into machine code.
            </p>
            <div className="mt-8 flex flex-wrap gap-3">
              <CtaLink to="/install">Install</CtaLink>
              <CtaLink to="/docs" variant="secondary">
                Read the docs
              </CtaLink>
            </div>
            <p className="mt-5 text-base text-dim">
              Version 0.1.0, for Linux. The language still changes.
            </p>
          </div>
          <Trace />
        </div>
      </section>

      <section className={`bg-mist ${BAND}`}>
        <div className={WIDE}>
          <h2 className={TITLE}>The first sign of a line says what it does</h2>
          <p className="mt-5 max-w-[40rem] text-pretty text-lg leading-8 text-dim">
            There are no keywords. These are all the signs, and once you know them you can read any
            program down its left edge.
          </p>
          <dl className="mt-10 grid grid-cols-1 gap-x-10 sm:grid-cols-2 lg:grid-cols-3">
            {signs.map((sign) => (
              <div
                className="grid grid-cols-[3.25rem_minmax(0,1fr)] items-center border-t border-ink/20 py-3"
                key={sign.term}
              >
                <dt className="font-mono text-[2rem] font-semibold leading-none text-signal">
                  {sign.term}
                </dt>
                <dd className="text-base leading-6">{sign.text}</dd>
              </div>
            ))}
          </dl>
        </div>
      </section>

      <section className={BAND}>
        <div className={`grid grid-cols-1 gap-x-10 gap-y-16 lg:grid-cols-2 ${WIDE}`}>
          {features.map((feature) => (
            <article className="flex min-w-0 flex-col" key={feature.title}>
              <h2 className="text-3xl font-semibold leading-tight tracking-[-0.035em]">
                <Link
                  className="decoration-signal decoration-[3px] underline-offset-[6px] hover:underline"
                  to={feature.to as "/"}
                >
                  {feature.title}
                </Link>
              </h2>
              <p className="mb-6 mt-3 max-w-[34rem] text-pretty text-lg leading-7 text-dim">
                {feature.text}
              </p>
              <Code
                className="flex flex-1 flex-col bg-mist [&>pre:first-child]:flex-1"
                code={feature.code}
                output={feature.output ?? feature.terminal}
              />
            </article>
          ))}
        </div>
      </section>

      <section className={`bg-mist ${BAND}`}>
        <div className={`grid grid-cols-1 items-center gap-10 lg:grid-cols-2 lg:gap-16 ${WIDE}`}>
          <div>
            <h2 className={TITLE}>Say what must hold, and have it proved</h2>
            <p className="mt-5 max-w-[34rem] text-pretty text-lg leading-8 text-dim">
              This function promises to return less than it was given. The program checks that as it
              runs. <code className="text-base text-ink">xo verify</code> looks at every input at
              once, and finds the one where the promise breaks.
            </p>
            <div className="mt-8">
              <CtaLink to="/docs/contracts">Contracts</CtaLink>
            </div>
          </div>
          <div className="min-w-0 overflow-hidden rounded-3xl">
            <Code className="rounded-none bg-white" code={proof.code} />
            <pre
              aria-label="What xo verify says"
              className="whitespace-pre-wrap bg-ink px-5 py-5 text-[0.875rem] leading-[1.7] text-white"
              tabIndex={0}
            >
              <code>{proof.says}</code>
            </pre>
          </div>
        </div>
      </section>

      <section className={`bg-signal ${BAND}`}>
        <div className={`grid grid-cols-1 items-center gap-10 lg:grid-cols-2 lg:gap-16 ${WIDE}`}>
          <pre
            aria-label="A program whose function step is replaced while it runs"
            className="order-last whitespace-pre-wrap rounded-3xl bg-ink px-6 py-7 text-[0.875rem] leading-[1.9] text-white lg:order-first"
            tabIndex={0}
          >
            <code>
              {swap.split("\n").map((line) => (
                <span className={`block ${line.startsWith("[") ? "text-signal" : ""}`} key={line}>
                  {line}
                </span>
              ))}
            </code>
          </pre>
          <div>
            <h2 className={TITLE}>Change a program while it runs</h2>
            <p className="mt-5 max-w-[34rem] text-pretty text-lg leading-8">
              Save a file, and the functions you changed take the place of the old ones. Variables
              keep their values. The tick count goes on from where it was, and so does a web
              server.
            </p>
          </div>
        </div>
      </section>

      <section className={BAND}>
        <div className={WIDE}>
          <h2 className={TITLE}>Built into the compiler</h2>
          <dl className="mt-10 grid gap-x-10 sm:grid-cols-2 lg:grid-cols-3">
            {modules.map((module) => (
              <div className="border-t-2 border-ink py-4" key={module.term}>
                <dt className="font-mono text-base font-semibold">{module.term}</dt>
                <dd className="mt-1 text-base leading-6 text-dim">{module.text}</dd>
              </div>
            ))}
          </dl>
          <p className="mt-10 max-w-[42rem] text-pretty text-lg leading-8">
            For the rest there is C.{" "}
            <code className="rounded-md bg-mist px-1.5 py-0.5 text-base">/ c/sqlite3</code> reads the
            header, and you can call the library, with{" "}
            <Link
              className="font-semibold underline decoration-signal decoration-[3px] underline-offset-4"
              to={"/docs/c" as "/"}
            >
              no bindings to write
            </Link>
            .
          </p>
        </div>
      </section>

      <section className={`bg-mist ${BAND}`}>
        <div className={`grid grid-cols-1 items-center gap-10 lg:grid-cols-2 lg:gap-16 ${WIDE}`}>
          <div>
            <h2 className={TITLE}>Build it and try it</h2>
            <p className="mt-5 max-w-[34rem] text-pretty text-lg leading-8">
              You need Linux, Clang, make, and LLVM.
            </p>
            <div className="mt-8">
              <CtaLink to="/install">What you need, in full</CtaLink>
            </div>
          </div>
          <InstallSnippet code={buildCommands} />
        </div>
      </section>
    </main>
  );
}
