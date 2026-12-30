# Contributing to LivePlay

Thanks for helping. LivePlay runs live shows, so the most important rule is that a change must never cost an operator their audio, their control of the show or a saved project.

## Where things go

| You have | Go to |
|---|---|
| A bug | [Open a bug report](https://github.com/tdoukinitsas/liveplay/issues/new/choose) |
| An idea or feature request | [Discussions, Ideas](https://github.com/tdoukinitsas/liveplay/discussions/categories/ideas) |
| A question | [Discussions, Q&A](https://github.com/tdoukinitsas/liveplay/discussions/categories/q-a) |
| Time to write code | [Open issues](https://github.com/tdoukinitsas/liveplay/issues), grouped by version in [milestones](https://github.com/tdoukinitsas/liveplay/milestones) |

Every open issue is either a bug or work we have agreed to do. Ideas start in Discussions and become an issue once they are accepted.

## Make a change

1. **Pick an issue and comment on it**, so nobody else starts the same work. For a small fix without an issue, just open the pull request.
2. **Look at the issue's milestone.** It is the version the change ships in.
3. **Branch from that version's dev branch.** Its name is the milestone plus `-dev`: milestone `2.7.0` means branch `2.7.0-dev`.
4. **Open your pull request against the same branch**, not `main`. Mention the issue in the description.
5. **Don't change the version number.** That happens once, when the release is made.

| Change | Where the pull request goes |
|---|---|
| Fix for a bug in the released version | The next patch version, such as `2.6.2-dev` |
| New feature, or a change to how something works | The version in the issue's milestone, such as `2.7.0-dev` |
| Feature for a version with no branch yet | Ask on the issue first |
| Docs, website or repository files only | `main` |

`main` always matches the latest release. [Versions and branches](https://github.com/tdoukinitsas/liveplay/wiki/Versions-and-branches) in the wiki explains this in more detail.

## Before you open the pull request

- Run the [checks for the area you changed](docs/DEVELOPMENT.md#checks) and say in the pull request which ones you ran.
- Say what you couldn't test, such as a platform or a device you don't have.
- Keep to one topic. Two small pull requests are easier to review than one large one.
- Open it as a draft if you want early feedback.
- AI tools are welcome. You are still responsible for what you submit, so read it and test it first.

## Learn more

- [Wiki](https://github.com/tdoukinitsas/liveplay/wiki): how we plan, sort issues and make releases
- [Development](docs/DEVELOPMENT.md): build, run and check LivePlay
- [Contributor documentation](docs/README.md): architecture, event plugins and settings
- [Roadmap board](https://github.com/users/tdoukinitsas/projects/2): what is planned for each version, and who is working on it

LivePlay is licensed under [AGPL-3.0-only](LICENCE.txt), and contributions are accepted under the same licence.
