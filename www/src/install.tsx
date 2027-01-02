import { Text } from "./components/code";
import { CtaLink } from "./components/cta-link";
import { InstallSnippet } from "./components/install-snippet";
import { REPOSITORY } from "./docs/site";

export const buildCommands = `git clone ${REPOSITORY}.git
cd axon
make
build/xo run examples/fib.xo`;

const NEEDS = [
  { term: "Linux", text: "and GNU Make" },
  { term: "Clang", text: "version 21 or newer. GCC 15 or newer works too." },
  { term: "LLVM", text: "with `llvm-config` on your `PATH`. It is made with LLVM 23." },
];

const EXTRAS = [
  { term: "xo verify", text: "needs the solver `z3` on your `PATH`." },
  { term: "C libraries", text: "need libclang and `pkg-config`." },
  { term: "https", text: "needs OpenSSL 3 or 4." },
];

const HEADING = "text-2xl font-semibold tracking-[-0.035em] sm:text-3xl";

function Needs({ items }: { items: { term: string; text: string }[] }) {
  return (
    <dl className="mt-5 grid gap-x-8 sm:grid-cols-3">
      {items.map((item) => (
        <div className="border-t-2 border-ink py-4" key={item.term}>
          <dt className="text-lg font-semibold">{item.term}</dt>
          <dd className="mt-1 text-base leading-7 text-dim">
            <Text>{item.text}</Text>
          </dd>
        </div>
      ))}
    </dl>
  );
}

export function InstallPage() {
  return (
    <main>
      <div className="bg-mist px-5 pb-14 pt-32 sm:px-8 lg:pt-40">
        <div className="mx-auto max-w-4xl">
          <h1 className="text-[clamp(2.5rem,6vw,4rem)] font-semibold leading-none tracking-[-0.035em]">
            Install Axon
          </h1>
          <p className="mt-5 max-w-[36rem] text-pretty text-xl leading-8">
            There are no packages yet. You build the compiler from its source.
          </p>
        </div>
      </div>
      <div className="px-5 py-16 sm:px-8 lg:py-20">
        <div className="mx-auto max-w-4xl space-y-16">
          <section>
            <h2 className={HEADING}>What you need</h2>
            <Needs items={NEEDS} />
          </section>
          <section>
            <h2 className={HEADING}>Build it</h2>
            <div className="mt-6">
              <InstallSnippet code={buildCommands} />
            </div>
            <p className="mt-5 text-lg leading-8 text-dim">
              <Text>If `llvm-config` is somewhere else, use `make LLVM_CONFIG=/path/to/llvm-config`. To build with GCC, use `make CC=gcc`.</Text>
            </p>
          </section>
          <section>
            <h2 className={HEADING}>Try the examples</h2>
            <div className="mt-6">
              <InstallSnippet
                code={`build/xo run examples/shapes.xo
build/xo run examples/tasks.xo
build/xo run --watch examples/live_counter.xo
build/xo build examples/fib.xo && ./fib`}
              />
            </div>
          </section>
          <section>
            <h2 className={HEADING}>Only for some programs</h2>
            <Needs items={EXTRAS} />
          </section>
          <div className="flex flex-wrap gap-3">
            <CtaLink to="/docs">Read the docs</CtaLink>
            <CtaLink to="/docs/leaders" variant="secondary">
              Learn the signs
            </CtaLink>
          </div>
        </div>
      </div>
    </main>
  );
}
