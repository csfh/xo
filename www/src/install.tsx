import { CtaLink } from "./components/cta-link";
import { InstallSnippet } from "./components/install-snippet";

export function InstallPage() {
  return (
    <main className="min-h-screen bg-white px-6 pb-24 pt-32 text-slate-950 sm:pt-36">
      <div className="mx-auto w-full max-w-3xl">
        <h1 className="text-3xl font-semibold tracking-normal text-slate-950 sm:text-4xl">
          Install xo
        </h1>
        <p className="mt-4 text-pretty text-lg leading-8 text-slate-600">
          Build the C23 compiler from source. You need a C23-capable compiler,{" "}
          <span className="font-mono font-semibold text-slate-800">make</span>, and{" "}
          <span className="font-mono font-semibold text-slate-800">LLVM 23</span> development
          headers.
        </p>

        <section className="mt-14">
          <h2 className="text-xl font-semibold tracking-normal text-slate-950 sm:text-2xl">
            Build from source
          </h2>
          <p className="mt-4 text-pretty text-base leading-7 text-slate-600 sm:text-lg sm:leading-8">
            Clone the repository, compile the release and sanitized debug binaries, and run the
            test suite.
          </p>
          <div className="mt-6">
            <InstallSnippet
              code={`git clone https://github.com/csfh/xo.git
cd xo
make
make debug
make test`}
            />
          </div>
        </section>

        <section className="mt-14">
          <h2 className="text-xl font-semibold tracking-normal text-slate-950 sm:text-2xl">
            Run the examples
          </h2>
          <p className="mt-4 text-pretty text-base leading-7 text-slate-600 sm:text-lg sm:leading-8">
            Use <span className="font-mono font-semibold text-slate-800">build/xo</span> for
            JIT runs, benchmarks, native builds, and live hot-swap watch sessions.
          </p>
          <div className="mt-6">
            <InstallSnippet
              code={`./build/xo run examples/shapes.xo
./build/xo run examples/closures.xo
./build/xo run --watch examples/live_counter.xo
./build/xo build -o fib examples/fib.xo`}
            />
          </div>
        </section>

        <section className="mt-14">
          <h2 className="text-xl font-semibold tracking-normal text-slate-950 sm:text-2xl">
            Next steps
          </h2>
          <div className="mt-6 flex flex-wrap gap-3">
            <CtaLink to="/docs">Read docs</CtaLink>
            <CtaLink to="/docs/idiomatic" variant="secondary">
              Idiomatic xo
            </CtaLink>
            <CtaLink to="/docs/toolchain" variant="ghost">
              Toolchain & hot swap
            </CtaLink>
          </div>
        </section>
      </div>
    </main>
  );
}

export default InstallPage;
