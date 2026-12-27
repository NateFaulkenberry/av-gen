# Music intelligence, part 4: targets

Fixed on 2026-12-23, after the baseline (E1) and before the candidate trials (E3 to E5) and the wide Apple trial (E2) ran. These numbers do not move once results are in. A changed target needs a dated note here saying why.

**What had already been seen.** An exploratory first look ran Apple's framework on the eight generated songs and seven real ones. So those 15 songs cannot decide whether Apple is adopted. The sets below, which nobody has run it on, decide.

## What "clearly better" means

A candidate is compared with our own engine song by song, on the same audio.

It is **clearly better** at a capability when all of these hold:

1. The mean gain is at least the size in the table.
2. The 95% interval of that gain (bootstrap over songs, 10,000 draws, fixed seed) stays above zero.
3. No song set of ten or more songs loses more than 0.02 on its mean.

| Capability | Measure | Least gain | Sets that decide |
|---|---|---|---|
| Beats | F-score, 70 ms | 0.05 | Tiny AAM, Candombe, JazzSAMBA, mshoxxDB |
| Bar lines | Downbeat F-score, 70 ms | 0.08 | The same |
| Tempo | Share of songs right within 4%, half and double counted as wrong | 0.10 | Tiny AAM, JazzSAMBA, mshoxxDB |
| Sections | Boundary F-score at 3 s, with no loss over 0.02 at 0.5 s | 0.08 | Tiny AAM, JazzSAMBA |
| Repeats | Grouping F-score | 0.05 | Tiny AAM, JazzSAMBA |
| Key | Standard weighted score | 0.05 | GiantSteps+, Tiny AAM, JazzSAMBA |

Some truth is offset by a constant from the audio (several Candombe and mshoxxDB songs by 110 to 170 ms). Beat scores are therefore given twice: as they are, and with one constant shift per song removed for every method alike. The shifted score decides beats; the plain one is always printed beside it.

**Note, 2026-12-25: one exception.** Apple's key loses 0.055 on Tiny AAM (20 computer-composed songs) and gains 0.14 or more on GiantSteps+, JazzSAMBA and 300 Beatport songs. By rule 3 it is not clearly better. It is kept first all the same; the reasons are in ADR-3204. The rule stands for everything else.

## Conditions for adopting any provider

- Two runs on the same file agree: beats within 20 ms and sections within half a second, on at least 90% of songs. Where they do not, the result must be stored once and marked uncertain.
- At most 60 seconds and 2 GB for a four-minute song, in the background.
- Its licence allows commercial use of the code, the weights and the output.
- With it removed, everything still works.

## Targets for our own analysis (M2)

| Capability | Baseline | Target |
|---|---|---|
| Beatless music (G2, and the beatless real songs) | Invents 267 beats on G2 | Says there is no steady beat, and still gives sections. No steady 4/4 song is called beatless |
| Sections, Tiny AAM | 0.67 at 3 s | No loss from adding the beatless path |
| Key, weighted score | None today | 0.70 on Tiny AAM; 0.60 on GiantSteps+ |
| Events on generated songs | None today | Precision and recall at least 0.8 within one bar, over all eight |
| False drops on G8 | Not measured | None |
| Entrances and exits on real songs, given the stems | None today | F-score at least 0.8 within one second against the loudness rule |
| Integrated loudness | None today | Within 0.1 LU of a reference signal of known loudness |
| Confidence | "High" is right 55 to 100% of the time, by set | Anything marked high is right at least 80% of the time, on the scoring sets together |

## Other trials

- **Basic Pitch (E4):** adopt if its notes score at least 0.60 (onset and pitch, 50 ms) on the melodic stems of mshoxxDB, median over stems. Otherwise drop.
- **CLAP (E5):** one quick pass, no tuning. Adopt only if it clears the "repeats" row.
- **Audio-language model (E6):** one short trial at the end, or none. It cannot be adopted from that trial; it can only earn a recommendation.

## Tuning rules

- Thresholds are set only on generated songs and on sets marked `tune`. Sets marked `score` only score.
- "Lithium" stays unopened until the end.
- Nothing is ever tuned or trained on the output of Apple's framework. Its licence forbids using that output to improve another model.
