/**
 * Lets `node --test` load the app's pure TypeScript modules as they are: Node strips the types, and
 * this hook resolves the extensionless relative imports the bundler accepts ("./i18n/common") to
 * their `.ts` files. Only modules without JSX can be loaded this way.
 */
import { registerHooks } from "node:module";

registerHooks({
  resolve(specifier, context, next) {
    if (/^\.{1,2}\//.test(specifier) && !/\.[cm]?[jt]sx?$/.test(specifier)) {
      try {
        return next(`${specifier}.ts`, context);
      } catch {
        /* not a .ts module: resolve as written */
      }
    }
    return next(specifier, context);
  }
});
