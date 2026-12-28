# hugr-node

What this repository is, how it is built and tested: [README.md](README.md). Each feature has a spec in `specs/`.

## Documentation for users

Which text to update and when (docs site, changelog, the page on hugr-lab.com/extensions) is in the skill
`extension-docs:extension-docs`. Use it before a pull request that changes what users see and before a release. If you do
not have it, ask the user to install it:
`claude plugin marketplace add hugr-lab/extensions && claude plugin install extension-docs@hugr-lab`

The pages for users are the `.md` files directly in `docs/`: the platform's documentation site takes them at the release
its chart pins.
