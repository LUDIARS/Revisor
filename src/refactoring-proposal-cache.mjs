import { projectRefactoringProposals, refactoringProposal } from "./refactoring-proposal.mjs";

/**
 * repositories API のリファクタリング提案を、 一覧の記録から導く。
 *
 * 一覧の記録は解析結果 (`anatomia`) を持たず、 1 件の解析結果は数 MB ある。
 * repositories API は Concordia の定期同期から何度も呼ばれるので、 PR ごとの判定結果を
 * (id, updatedAt) で覚え、 記録が変わらない限り解析結果を読み直さない。 覚えるのは
 * 直近の投影で参照した判定だけにして、 消えた PR の分を溜めない。
 *
 * @implements SPEC-REFACTORING-PROPOSAL
 */
export class RefactoringProposalCache {
  #proposals = new Map();

  /** @param {(id: string) => Promise<object | null>} loadAnatomia 1 件の解析結果を読む。 */
  constructor(loadAnatomia) {
    this.loadAnatomia = loadAnatomia;
  }

  async project(repositories, pullRequests) {
    const referenced = new Map();
    const proposalOf = async (pr) => {
      const key = `${pr.id}\0${pr.updatedAt}`;
      let proposal = this.#proposals.get(key);
      if (!proposal) {
        const anatomia = pr.anatomia ?? await this.loadAnatomia(pr.id);
        proposal = refactoringProposal({ ...pr, anatomia });
      }
      referenced.set(key, proposal);
      return proposal;
    };
    const projected = await projectRefactoringProposals(repositories, pullRequests, { proposalOf });
    this.#proposals = referenced;
    return projected;
  }
}
