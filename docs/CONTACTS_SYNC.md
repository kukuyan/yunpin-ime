# Private contacts in YunPin

Use one Mac as the source. The contact producer supplies a complete UTF-8 TSV
with a comment header and text, space-separated Pinyin, and source columns.
Each reading is a separate row. YunPin reads the file in place and discards
the original account label after validating the row. Its usual device identity,
encrypted local store, outbox and signed encrypted relay are reused.

With the updated Mac sync agent and Rime engine installed, run
`platform/macos/scripts/manage-contacts-sync.sh install /absolute/sync-agent /absolute/contact-export`
from the logged-in user account. The job runs on load, daily at 13:00, and
again at 19:00 to retry if the source, device or relay was unavailable earlier.
Both times use the Mac's system timezone. The exporter should publish its full
file atomically before 13:00. Use the same existing sync profile on receivers.
R0W receives changes through its normal YunPin sync. On iPhone, the app
publishes the private snapshot to the keyboard after its usual sync.
While the source Mac still runs an older keyboard, the optional
`--publisher-only` argument starts the same daily encrypted transport without
publishing a local input snapshot. Reinstall the job without that argument
when the updated Mac engine is active.

The importer changes one source only. A missing or malformed export leaves the
prior state intact. A valid header-only export denotes an empty contact list.
Import logs report counts or validation errors without phrases, readings or
account labels. Use only synthetic exports in tests and CI.

Contact records have their own opaque IDs and consume a separate desktop
snapshot budget. When an ordinary private entry has the same text and reading,
it supplies the visible candidate. Contacts use exact full spellings and
weight one with no pin or recency boost. On the desktop, an existing first
choice for the same complete spelling retains its place. An exact contact
can use the second private slot when it holds an unpinned homophone.

Older clients can advance their regular sync cursor because the records use
the existing phrase envelope. A reserved reading prefix and source marker
identify the independently keyed records. Their legacy phrase state is a
tombstone. For contact-aware clients, odd generations represent added
readings and even generations represent removed readings, so legacy clients
also retain enough state for a later upgrade.

To pause the daily import, run
`platform/macos/scripts/manage-contacts-sync.sh disable`. To withdraw
previously published contacts as well, pause the job first and run
`/absolute/sync-agent contacts clear --sync` on the source Mac. Clearing
withdraws the contact candidates as the other devices synchronize. Ordinary
personal vocabulary follows its existing independent lifecycle.
