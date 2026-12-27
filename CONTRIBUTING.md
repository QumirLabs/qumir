*Thank you for your interest in contributing to Qumir!*

When in doubt about how to implement something or how it fits into the project, please open an issue for discussion first.

# Pull requests

* File PRs against `master`.
* One fix or one feature per PR. Do not stack PRs on top of each other: open the next one after the previous one is merged.
* PRs are squash-merged, so the PR title becomes the commit title on `master`. Keep it to one line that says what the change does.
* Commit messages use only ASCII, Russian letters and `№`; CI checks them with `tools/check_commits.py`.
* Every fix comes with a test that fails without it: a case in `test/regtest/cases/` with its golden in `test/regtest/goldens/`, or a unit test in `test/`. A compile error is tested by a regression case whose golden holds the error text. One small test per bug is usually enough.
* CI must pass. Tests use GoogleTest and are built with `-DQUMIR_BUILD_TESTS=ON`; run them with `ctest --test-dir build --output-on-failure`.
* Keep the diff small: do not reformat or refactor code that the change does not need.
* Do not duplicate logic. If the same check is needed in two places, move it into a helper.

# Code style

Follow the [code style](docs/arch/codestyle.md) and the style of the surrounding code:

* Namespaces start with `N`, types with `T`, interfaces with `I`, enums with `E`; local variables are `camelCase`.
* Braces are always written, even around a single statement.
* Comments are in English and short: they say why, not what. `tools/check_text.py` checks their characters in CI.

# AI-assisted contributions

Using AI assistants for contributions is fine if you take responsibility for the code in question, i.e. you understand it fully, have reviewed it, and are willing to work with maintainers to address any feedback in your pull request.
Please do **not** include AI tools in your commit history or PR descriptions: no `Co-Authored-By` trailers and no "Generated with" lines. Every commit should be wholly owned by humans. CI rejects commits whose author, committer or co-author is a bot or an AI assistant (`tools/check_commits.py`).

Furthermore, by contributing AI-assisted or AI-generated code to this repository, you additionally assert that you have exercised sufficient review, judgement and creative direction over such tools such that the resulting material can reasonably be considered your original creation. You are not aware of any third-party license, intellectual property claim or other restriction arising from any AI usage that is associated with any part of your contribution.

# Contributor License Agreement

Before your first PR can be merged, you need to sign the [QumirLabs Contributor License Agreement](https://github.com/QumirLabs/.github/blob/main/CLA.md). The CLA check comments on your PR and asks for it; to sign, reply to the PR with this comment:

```
I have read the CLA Document and I hereby sign the CLA
```

You sign once, and the signature covers your contributions to all QumirLabs projects. You keep the copyright in your contributions; the CLA gives the maintainer a license to use them, including the right to distribute them under other license terms.

# License

Qumir is licensed under the [BSD 2-Clause License](LICENSE). By contributing, you agree that your contribution is licensed under it and under the terms of the CLA.
