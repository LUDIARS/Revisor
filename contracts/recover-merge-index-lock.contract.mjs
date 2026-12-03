export default {
  post: (removed, [repository]) => {
    return removed === false
      || (removed === true && Boolean(repository.registeredRootPath)
        && repository.rootPath !== repository.registeredRootPath)
      || "lock recovery must use an isolated merge repository";
  },
};
