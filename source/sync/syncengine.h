#ifndef SYNC_SYNCENGINE_H
#define SYNC_SYNCENGINE_H

#include <map>
#include <memory>
#include <set>
#include <string>
#include <vector>

#include "../modules/manifest.h"
#include "../modules/syncprovider.h"
#include "extfilter.h"

// ---------------------------------------------------------------------------
// Sync direction per configured path
// ---------------------------------------------------------------------------
enum SyncDirection
{
    SYNC_BOTH,       // bidirectional (download + upload)
    SYNC_UPLOAD_ONLY // legacy / one-way upload
};

struct SyncEntry
{
    std::string localBase;               // absolute local path, e.g. /3ds/Checkpoint/saves
    std::string remoteName;              // remote folder as 3DSync.ini spells it, e.g. Checkpoint/Saves
    std::string name;                    // the same lowercased, for Only=, [Filter] and Folder.
    std::vector<std::string> localFiles; // relative paths discovered locally
    SyncDirection direction;
    // Files on either side that do not match are left out of the sync.
    ExtensionFilter filter;
    // A conflict with a remote that has no content hash: the largest file,
    // in bytes, downloaded to see whether it really differs from the 3DS's
    // copy.  0 never compares (an entry built in code); [Sync] CompareUpTo=0
    // sets no limit instead (COMPARE_UP_TO_UNLIMITED).
    long long compareUpTo = 0;
    // The manifest scope of every remote configured, connected or not.  A
    // record under a scope outside it belongs to a remote no longer in the
    // config and never counts as reachable later (#59 B5).  Empty: every
    // scope counts (an entry built in code).
    std::set<std::string> configuredScopes;
};

// ---------------------------------------------------------------------------
// ConflictChoice / SyncUi
// ---------------------------------------------------------------------------
// The engine needs two things from the outside world that are not a remote:
// a way to notice the user asking to stop, and a way to resolve a conflict.
// Both arrive through SyncUi, so the decision table below can be driven by the
// 3DS console in the app and by a scripted stand-in in the tests.
// ---------------------------------------------------------------------------
enum ConflictAction
{
    CONFLICT_KEEP, // keep the side at ConflictChoice::side
    CONFLICT_SKIP,
    CONFLICT_CANCEL
};

struct ConflictChoice
{
    ConflictAction action;
    int side; // index into the sides offered, for CONFLICT_KEEP

    static ConflictChoice keep(int side) { return {CONFLICT_KEEP, side}; }
    static ConflictChoice skip() { return {CONFLICT_SKIP, -1}; }
    static ConflictChoice cancel() { return {CONFLICT_CANCEL, -1}; }
};

// The name the 3DS goes by among the sides of a conflict.  It is always the
// first side offered when it is one of them.
extern const char *const LOCAL_SIDE;

class SyncUi
{
public:
    virtual ~SyncUi() {}

    // Polled between files.  Latches: once it answers true it keeps doing so.
    virtual bool cancelRequested() = 0;

    // Called when the engine itself decides to stop, so the caller's view of
    // cancellation matches the engine's.
    virtual void requestCancel() = 0;

    // localPath changed on more than one side since they last agreed.  sides
    // names each of them, LOCAL_SIDE or a participant's label; there are at
    // least two.
    virtual ConflictChoice resolveConflict(const std::string &localPath,
                                           const std::vector<std::string> &sides) = 0;
};

// ---------------------------------------------------------------------------
// SyncSummary  — accumulates per-file outcomes for end-of-sync report
// ---------------------------------------------------------------------------
struct SyncSummary
{
    int uploaded;
    int downloaded;
    std::set<std::string> checkedPaths; // full localPath, deduplicates across entries
    struct FileAction
    {
        std::string path;
        std::string action;
        // Which remote(s) it happened with: "Dropbox", or "SMB, WebDAV" for
        // one upload to each.  Empty for "skipped", which concerns them all.
        std::string remote;
    };
    std::vector<FileAction> changes;
    // Transfers that failed ("upload" / "download" and the local path).  They
    // are retried next run, but this run did not do them, and saying "up to
    // date" over them is how a backup silently stops being one.
    std::vector<FileAction> failures;
    // Whole entries or remotes that were not synced: not reached, a folder
    // that could not be resolved or listed, a run stopped by a fatal error.
    std::vector<std::string> problems;
    SyncSummary() : uploaded(0), downloaded(0) {}

    bool hasErrors() const { return !failures.empty() || !problems.empty(); }
};

// The "--- Sync Summary ---" block, one console line per element, colour
// codes included.  Kept here rather than in main.cpp so it can be tested.
std::vector<std::string> summaryLines(const SyncSummary &summary);

// The one-line result for the bottom screen, e.g. "2 up, 1 down".
std::string summaryResult(const SyncSummary &summary);

// ---------------------------------------------------------------------------
// syncEntry  — sync one SyncEntry across every remote that holds it
// ---------------------------------------------------------------------------
// An n-way sync: every participant is listed first, then each file is decided
// once with all sides in view.  The side that changed wins and its version is
// copied to every other; when several changed, the user picks one.  Order does
// not matter, a remote that missed a change is brought up to date rather than
// taken for one that made it, and two remotes changing the same file are a
// conflict between them instead of one silently overwriting the other.
//
// A file missing from a side is fetched again, never deleted elsewhere.
// ---------------------------------------------------------------------------
struct Participant
{
    SyncProvider *provider;
    std::string label;     // for the log, prompts and summary: "SMB"
    std::string keyPrefix; // manifest key scope, without the '|'
    // Only ever receives: it is never a source of a change, is never asked
    // about, and files that exist only there are left alone.  Every remote
    // is one for an upload-only entry.
    bool sink;
    // The reverse: never written to.  A change made there is copied to the
    // 3DS and every other side, but one made elsewhere never reaches it, and
    // it takes no part in an upload-only entry.
    bool readOnly;

    // Filled in by syncEntry().
    std::string root;
    std::map<std::string, RemoteFileInfo> files;
    bool listed;
    // Folded names (asciiLower) this remote lists in two spellings: it takes
    // no part in those files, the other sides do (#59 S4).
    std::set<std::string> caseClashes;

    Participant(SyncProvider &p, const std::string &label, const std::string &keyPrefix,
                bool sink = false, bool readOnly = false)
        : provider(&p), label(label), keyPrefix(keyPrefix), sink(sink), readOnly(readOnly),
          listed(false)
    {
    }
};

// Returns false once cancellation was requested.  A participant that hits a
// fatal error is dropped for the rest of the entry and the others carry on:
// the caller checks hasFatalError() on each afterwards.
bool syncEntry(std::vector<Participant> &participants, Manifest &manifest,
               const SyncEntry &entry, SyncSummary &summary, SyncUi &ui);

// syncEntry() with a single remote.  uploadOnly makes it a sink.  Returns false
// if a fatal provider error occurred or cancellation was requested.
bool performSync(SyncProvider &provider, Manifest &manifest, const SyncEntry &entry,
                 SyncSummary &summary, bool uploadOnly, SyncUi &ui);

// ---------------------------------------------------------------------------
// Review first: decide everything, then transfer
// ---------------------------------------------------------------------------
// syncEntry() decides each file and carries it out at once, so a conflict can
// come up between two long transfers.  A review-first sync instead plans every
// entry (planEntry(): listings, comparisons, every conflict asked), shows what
// it will do, and only then applies the plans (applyEntryPlan()), which needs
// nobody watching.  The participants must outlive their plan, and keep their
// listings: a plan points into both.
// ---------------------------------------------------------------------------
struct FilePlan; // syncengine.cpp

struct EntryPlan
{
    const SyncEntry *entry;
    std::vector<std::unique_ptr<FilePlan> > files;

    EntryPlan();
    ~EntryPlan(); // where FilePlan is complete
    EntryPlan(const EntryPlan &) = delete;
    EntryPlan &operator=(const EntryPlan &) = delete;
};

struct PlanCounts
{
    int downloads = 0; // files fetched to the 3DS
    int uploads = 0;   // file copies sent, one per remote
};

// Lists every participant and decides every file, asking about conflicts, but
// transfers nothing and leaves the manifest as it was.  False once
// cancellation was requested.
bool planEntry(std::vector<Participant> &participants, Manifest &manifest,
               const SyncEntry &entry, EntryPlan &plan, SyncSummary &summary, SyncUi &ui);
// Carries the plans out, stopping between (and, through the transfers' own
// check, inside) files when cancellation is requested.  A 3DS file changed
// since it was planned is left alone and reported.
void applyEntryPlan(EntryPlan &plan, Manifest &manifest, SyncSummary &summary, SyncUi &ui);
PlanCounts countPlan(const EntryPlan &plan);
// The review, under 50 columns: each file to transfer on a line of its own,
// then where from and where to.
std::vector<std::string> planLines(const EntryPlan &plan);

#endif
