// Excubitor data-export entrypoint (spec/feature/service-bootstrap.md#SPEC-SERVICE-SITE-BOOTSTRAP).
// Revisor state is site-local: the config holds secrets encrypted with this machine's master key,
// and registered repositories / PR records point at this machine's checkouts. It is not migrated
// between sites; each site registers its own repositories. Export therefore refuses explicitly
// instead of reporting an empty bundle as success.

console.error(
  "[revisor-site-data] data-export is not supported: Revisor state is site-local "
  + "(machine-bound secrets and checkout paths). Register repositories on the destination site instead.",
);
process.exit(1);
