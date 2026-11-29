// Excubitor data-import entrypoint (spec/feature/service-bootstrap.md#SPEC-SERVICE-SITE-BOOTSTRAP).
// Revisor state is site-local and never migrated (see export-data.mjs). Import refuses explicitly and
// leaves any existing Revisor config untouched.

console.error(
  "[revisor-site-data] data-import is not supported: Revisor state is site-local. "
  + "Nothing was changed.",
);
process.exit(1);
