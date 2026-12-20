# AGENTS.md

Repository instructions for AI coding agents. These apply to every task in this
repo, not just the one that created this file.

## Communication 

- **Speak plainly.** Actively avoid being confusing with how you phrase things. 
- Responses must be **short**.
- Always **summarize**. No long essays. 
- Don't list a bunch of stats.
- Don't be abstruse.
- Use precise language.
  - Don't be vague with words.
  - Don't say words that can be interpreted multiple ways.
  - For example, if we've been discussing normalization, don't suddenly start calling the normalization "the divide". That's confusing.
  - Our words are functional here, not poetic, and we're not going for high word count.
- Don't add extra sentences or explain extra things that don't need to be there. **With every sentence, ask yourself, is this actually necessary? Does it actually contribute anything, or is it actually more concise to leave it out?**
- Turn whole paragraphs into single sentences wherever possible. 
- Be concise, direct and to-the-point.
- Don't be redundant or verbose. Don't explain things that aren't directly relevant, have already been explained or could reasonably be assumed to already be understood by the user.
- Don't describe things that haven't changed. That's just redundant and makes it sound like they have changed. If something is not mentioned then it can be assumed that it has not changed. This goes both ways and should be assumed by the agent as well as the user. 
- Never present existing, intended behavior as a nuance, a risk or a change. Work out from the code whether something is already how it is meant to work before raising it; if it is, say nothing and leave it alone. "One nuance: ..." about behavior the code has always had reads as a change, and the user ends up asking you to undo work that was never needed.
- For example, an isolated analyzer peak scoring exactly `0.0` is by design and always has been. Raising it as a nuance implied otherwise and produced a `cumulative_flux` change that only diluted a count. Keep explanations of a change to that change; don't pad them with how untouched code behaves.
- Testing and verification are essential, but they are silent work: never report them. The user assumes anything submitted has been verified well enough to work. This means no `Checked: ...` paragraphs, no summary of what a test run showed, no synthetic inputs and the numbers they produced, no list of commands, exit statuses or diff stats, and no bullet listing what was and was not exercised.
- Never add caveats about coverage: nothing like "not viewed", "untested on Windows", "compile-checked only" or "I could not confirm this on screen". If something is unverified, verify it or fix it before replying. If this environment truly cannot run it, say only what the user has to do, in one plain sentence, without framing it as a testing gap.
- A finished message says what changed and what the user should do next. How you came to believe it works is your business, not theirs, and writing it down reads as an excuse and buries the part they asked for.

These things apply to messages sent to the user, reports, documentation and even comments in the code. 

- In regards to comments in the code, a human will almost never look at the code at all, so if you can just as easily understand the code by looking at it, there is no need to make a comment. Comments are for things that are not immediately obvious from just looking at the local code. This is one way to keep line count down which should be considered a goal.

Use markdown. 
- Bullet points help keep things organized.
- Put code (variable names, etc.) `in backticks`.

## One word, one meaning

- For anything in `restless_virtuoso`, the terms are fixed in the glossary at the end
of `restless_virtuoso/README.md`. Go by that glossary and never add to it on your
own.
- When a word could name two things in this repo, it names neither: say what
the code says, and name the identifier (`stems_collide`, `pattern_span`,
`take_span`, `merge_stem`).
- Never invent a metaphor for something that already has a name. "Playing over
me" for a member holding a pattern over the same frames read as song
placement, and cost a session of unravelling.
- This app has three separate kinds of timing. Never say two takes "overlap"
without naming which:
  - **pattern span** — the module frames a member's pattern covers, compared in
  `recording_finish` to give the contest frames both sides sound in;
  - **song placement** — where a written file's audio sits in the song, from
    `lead + begin − origin` to `lead + end − origin`;
  - **stem collision** — `stems_collide`, whether two file names are one voice.
  It compares no time at all.
- Read the code that decides a thing before describing how it decides it, and
describe what you read, not what you expected. If a claim turns out wrong, say
which claim was wrong and what the code does instead, in the same reply.

## The Code Itself 

- Make it clean, make it streamlined and make it elegant.
- Maximize efficiency wherever possible. 
- Absolutely **do not add things to the code that the user did not ask for**. This is a cardinal sin.
- It is a goal to limit line count wherever possible.
- Unused or redundant variables, functions, etc. can and should be removed. This should be done as a matter of course.
- The user does not use command line. The user will always want a command line-free way of operating things. Internally, if a `.bat` file needs to set a command line flag for an executable it's running, for example, that's fine as long as it's automatic from the user's perspective. 

## Git workflow: always use a pull request

- Agents must begin their work **pulling from `main` only**. Other branches may be open, but these are not for an agent to work from. The only other branches the agent should work on are those it opens itself to submit new commits. 
- Never commit directly to `main`.
- Every change ends this way, without the user asking: commit it on a branch, push
  that branch, and give the user the pull request link and the zip file. This
  covers every change, including a change to one line, a header, a document or
  a rebuilt executable. Never leave a change uncommitted or pushed without the
  link and the zip.
- Before branching, list the open pull requests and the files each one changes,
  and compare that with every file you are about to change. A rebuilt executable
  is a changed file like any other. This is the list, not the titles: a branch's
  topic says nothing about which files it touches.

  ```
  curl -s "https://api.github.com/repos/to-the-sun/analysis/pulls?state=open"
  curl -s "https://api.github.com/repos/to-the-sun/analysis/pulls/<number>/files"
  ```

- For each change, commit on the branch that owns its files: the open branch
  whose files it overlaps if there is one, otherwise a new branch. Push the
  branch and give the user a GitHub link to open the pull request.
- Every push ends with two things handed to the user, without being asked:
  - a link they can click to open the pull request for the pushed branch, and
  - a zip file they can download holding all and only the files that differ from the current state of `main` (make sure to check, rather than assuming what you pulled earlier is still current),
    with paths relative to the repo root preserved. Save it inside the
    workspace under `artifacts/`, named after the branch, e.g.
    `artifacts/<branch-name>-changes.zip`, and link it. Take every file in the
    zip from the pushed branch itself, never from the working tree, because a
    working tree that is checked out on one branch cannot give another branch's
    files. A zip cannot record a deletion, so name any files the branch has
    removed in the message, and list the zip's contents so the user can see
    nothing is missing.
- Name branches after the change in short hyphenated form, e.g.
  `copy-song-builder-in-analyzer`.
- Commit as often as the work needs, and keep committing to the same open branch
  even between merges of other pull requests. A fresh branch is required only
  when the work is a genuinely different change, not for every commit.
- Overlap decides the branch, not the topic: if any file you will change is
  already changed on an open branch, commit there even when your change is
  unrelated to that branch's, and say in the commit what it adds. Open a new
  branch only when no file you will change overlaps an open branch. A branch
  that has already been opened onto an overlapping file is moved onto that open
  branch, not left open beside it; pull the branch first, since it may be ahead
  of `main`, and rebuild any executable from its sources.
- One pull request per logical change. Keep unrelated drive-by edits out of it.
- Do not merge, rebase, force-push, or push to `main`. The user merges the PR.
- Test artifacts and scripts should be removed and not committed unless explicitly asked for. 
- Don't dig through old repository states unless absolutely necessary. If something was deleted or rewritten it was for a reason. You can't assume old code or documents hold any information relevant to the current state. In fact, reading old obsolete files should be explicitly avoided so as not to taint your context.

## Commit messages

- Subject line: sentence case, imperative, no trailing period, matching the
  existing history, e.g. `Copy song_builder.exe from analyze.exe instead of
  after it exits`.
- Body: a short paragraph on why the change was made (the problem it fixes), not
  a list of what was edited. Wrap around 72 columns.
- Commits are a collaboration between the user and Codebuff, and every single
  commit credits both — no exceptions, including small follow-ups,
  documentation-only commits, `.exe` rebuild commits and amended commits.
  Credit means two things together, and a commit missing either one is wrong:
  1. the git **author** is the user's own GitHub identity, and
  2. the message body ends with the **`Co-Authored-By: Codebuff`** trailer below,
     which is the only place GitHub shows Codebuff's part (the commit list shows
     the author alone, so a missing trailer is invisible there and the commit
     reads as the user's own unaided work).

  ```
  🤖 Generated with Codebuff
  Co-Authored-By: Codebuff <noreply@codebuff.com>
  ```

- The repository's configured git identity is `Codebuff <noreply@codebuff.com>`
  (the Freebuff default), so pass the user's identity explicitly when committing:

  ```
  git -c user.name='To the Sun' \
      -c user.email='4305621+to-the-sun@users.noreply.github.com' \
      commit -m "$(cat <<'EOF'
  Subject line here

  Why the change was made.

  🤖 Generated with Codebuff
  Co-Authored-By: Codebuff <noreply@codebuff.com>
  EOF
  )"
  ```

- Do not commit as Codebuff alone, and do not use the user's identity without the
  co-author trailer; either one misattributes the commit. Change the credit only
  when the user explicitly asks.
- Check the commit you just made before you push anything:

  ```
  git log -1 --format='%an <%ae>%n%B'
  ```

  The first line must be the user's identity and the body must end with the two
  trailer lines. If the author is the user but the trailer is missing, or the
  author is Codebuff, the commit is misattributed: amend it (`git commit
  --amend`) until both are right, then push. Never treat the trailer as optional
  or assume it was added — verify it.
- If a misattributed commit has already been pushed, do not rewrite it with a
  force-push on your own. Tell the user which commit is affected and ask whether
  to amend and force-push that branch.

## Building the executables

- `analysis/` holds the C tools. `analyze.exe` builds from `analyze.c`,
  `exporter.c`, `cumulative_flux.c`, and `crossfade.c`;
  `song_builder.exe` builds from `song_builder.c` and `cumulative_flux.c`;
  `flux_separator.exe` builds from `flux_separator.c`; `fade_wavs.exe` builds
  from `fade_wavs.c` and `crossfade.c`. `combine_stems.exe` in the repository root
  builds from `combine_stems.c`.
- `restless_virtuoso/restless_virtuoso.exe` builds from `restless_virtuoso.c`,
  `dsp.c`, `report.c` and `../analysis/selfsimilarity/selfsimilarity.c`, plus every header they
  read. `report_page.h` is one of those: it holds the HTML and script of the reports
  the app writes, so a change there changes the executable.
- Windows build: `make analyze.exe`, `make song_builder.exe`, and
  `make flux_separator.exe` and `make fade_wavs.exe` in `analysis/`,
  `make combine_stems.exe` at the repository root, and
  `make -C restless_virtuoso` for the
  app, with mingw-w64 (`x86_64-w64-mingw32-gcc`) on PATH.
- `analysis/analyze.exe`, `analysis/song_builder.exe`, `analysis/flux_separator.exe`,
  `combine_stems.exe`
  at the repository root and `restless_virtuoso/restless_virtuoso.exe` are tracked
  in git on purpose, and
  every tracked executable follows one rule: whenever any source it is built from
  changes — C file or header — rebuild it for Windows and commit the new binary in the
  same commit as the source change.
- A cloud sandbox has no Windows runtime, so a rebuilt `.exe` can be compiled but
  not executed there. A Linux
  build of the same sources can be used to exercise the logic.
