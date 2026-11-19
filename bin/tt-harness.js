#!/usr/bin/env node
// Runs the TypeScript sources directly (node >= 24 strips types), except when
// installed as a dependency, where node won't strip types and dist/ is used.
const inNodeModules = import.meta.dirname.split("/").includes("node_modules");
await import(inNodeModules ? "../dist/cli.js" : "../src/cli.ts");
