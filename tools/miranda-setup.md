# Miranda setup preview

`miranda-setup.exe` is a Windows installer helper. Its `migration-preview` command reads selected predecessor files using the caller's existing permissions.

```powershell
miranda-setup.exe migration-preview --format apollo `
  --settings 'C:\Imports\Apollo\sunshine.conf' `
  --apps 'C:\Imports\Apollo\apps.json'
```

Select `apollo` or `sunshine` explicitly. Supply `--settings`, `--apps`, or both. Paths must be absolute, drive-qualified Windows paths. Unicode names and spaces are accepted. Pass each option at most once and quote file paths when required by the shell. Each source file can be at most 4 MiB. A converted candidate can be at most 16 MiB per document.

The command writes one schema-versioned JSON object to stdout. `coverage` describes the selection and has the values `none`, `partial` or `complete`. A partial preview covers one document. Complete coverage means the caller selected both documents. Only `status: "preview_ready"` indicates that the selected inputs passed preview. Publication is a separate operation that requires both reviewed candidates and an eligible destination.

A complete successful preview returns `candidate_sha256`, the lowercase SHA-256 identity of its exact converted settings and application catalog. The hash covers the UTF-8 domain string `Miranda migration candidate v1`, then each document in settings and application order. An unsigned eight-byte little-endian length prefixes each document. A later installer operation can compare this identity with a separately confirmed preview before publication.

Diagnostics contain a `document`, a stable `code`, an optional one-based source `position` and an optional fixed `field` label. A settings position is a line number. An application position is a catalog row number. Unknown source-controlled field names are withheld. The rejection reason for each failed document appears first with `blocking: true`. The report includes up to 100 diagnostics and sets `diagnostics_truncated` when more were available. Stdout carries the status, diagnostics, and complete candidate identity.

| Exit code | Status | Meaning |
| --- | --- | --- |
| `0` | `preview_ready` | Conversion of all selected documents succeeded. Review any diagnostics. |
| `2` | `invalid_arguments` | The command, format, option set or path syntax was invalid. |
| `3` | `source_rejected` | A selected source could not be read or converted. |
| `70` | `internal_error` | Preview stopped on an unexpected error or could not write the report completely. An output failure may leave stdout empty or incomplete. |

Build the executable with `cmake --build <build-directory> --target miranda-setup`. Run the process regressions with `cmake --build <build-directory> --target test-miranda-setup-preview`.
Windows CI passes its configured Python interpreter to the same test script to exercise the subprocess with an unwritable stdout handle.
