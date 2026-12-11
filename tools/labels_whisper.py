"""Turn the spoken labels in a recording into an activity timeline (faster-whisper, offline).

  python labels_whisper.py <audio.wav> --out labels.csv [--model small] [--merged imu_LR_100Hz.csv]

Spoken protocol (see DATA_COLLECTION_PROTOCOL):
  "<ACTIVITY> [LEFT|RIGHT] START"  ...  "STOP"       -> one labelled segment
  "CORRECTION, <ACTIVITY>"                           -> relabels the last segment
  "CANCEL"                                           -> drops the last segment
  "SYNC NOW" / "SYNC END"                            -> marked as sync events
Everything not inside a START..STOP segment is "Other".

Use the merged audio (sync_pair.py output) so the times match the merged IMU CSV (t_s).
With --merged, an `activity` column (and `hand`) is added to a copy of that CSV.
Whisper output is a draft: check labels.csv (and the transcript) before training.
"""
import argparse, re
import numpy as np
import pandas as pd

HANDS = {"left", "right", "both"}


def words_of(wav, model_name):
    from faster_whisper import WhisperModel
    try:
        model = WhisperModel(model_name, device="cuda", compute_type="float16")
    except Exception:
        model = WhisperModel(model_name, device="cpu", compute_type="int8")
    segs, _ = model.transcribe(wav, language="en", word_timestamps=True, vad_filter=True,
                               initial_prompt="Sync now. Typing start. Stop. Drinking right start. Stop. "
                                              "Correction, writing. Cancel. Sync end.")
    out, text = [], []
    for s in segs:
        text.append(f"[{s.start:7.2f}-{s.end:7.2f}] {s.text.strip()}")
        for w in s.words:
            t = re.sub(r"[^a-z]", "", w.word.lower())
            if t:
                out.append((w.start, w.end, t))
    return out, text


def parse(words):
    segs, events, open_seg, i = [], [], None, 0
    while i < len(words):
        st, en, w = words[i]
        nxt = words[i + 1][2] if i + 1 < len(words) else ""
        if w == "sync" and nxt in ("now", "end", "and"):
            events.append((st, "SYNC " + ("NOW" if nxt == "now" else "END")))
            i += 2; continue
        if w in ("start", "started", "starting"):
            # label = up to 3 preceding words since the last keyword
            j, lab = i - 1, []
            while j >= 0 and len(lab) < 3 and words[j][2] not in ("stop", "start", "now", "end", "cancel") \
                    and st - words[j][1] < 2.0:
                lab.insert(0, words[j][2]); j -= 1
            if open_seg:  # START without STOP: close the previous segment here
                open_seg["end_s"] = words[j + 1][0] if lab else st
                segs.append(open_seg)
            hand = lab.pop() if lab and lab[-1] in HANDS else ""
            open_seg = {"start_s": en, "end_s": None, "label": " ".join(lab).upper() or "UNKNOWN", "hand": hand.upper()}
        elif w in ("stop", "stopped", "end") and open_seg:
            open_seg["end_s"] = st
            segs.append(open_seg); open_seg = None
        elif w == "correction" and segs:
            lab = [x[2] for x in words[i + 1: i + 4] if x[0] - en < 2.0 and x[2] not in ("start", "stop")]
            hand = lab.pop() if lab and lab[-1] in HANDS else segs[-1]["hand"].lower()
            segs[-1]["label"], segs[-1]["hand"] = " ".join(lab).upper(), hand.upper()
            segs[-1]["corrected"] = True
        elif w == "cancel" and segs:
            segs.pop()
        i += 1
    if open_seg:
        open_seg["end_s"] = words[-1][1]; open_seg["unclosed"] = True; segs.append(open_seg)
    return pd.DataFrame(segs), events


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("wav"); ap.add_argument("--out", required=True)
    ap.add_argument("--model", default="small"); ap.add_argument("--merged")
    a = ap.parse_args()
    words, text = words_of(a.wav, a.model)
    open(a.out.replace(".csv", "_transcript.txt"), "w", encoding="utf-8").write("\n".join(text))
    segs, events = parse(words)
    if len(segs):
        segs["dur_s"] = segs.end_s - segs.start_s
    segs.to_csv(a.out, index=False)
    print("\n".join(text))
    print(f"\nsync events: {events}")
    print(segs.to_string(index=False) if len(segs) else "no START..STOP segments found")
    if a.merged:
        m = pd.read_csv(a.merged)
        act = np.full(len(m), "Other", dtype=object); hand = np.full(len(m), "", dtype=object)
        for s in segs.itertuples():
            k = (m.t_s >= s.start_s) & (m.t_s < s.end_s)
            act[k], hand[k] = s.label, s.hand
        m["activity"], m["hand"] = act, hand
        path = a.merged.replace(".csv", "_labelled.csv")
        m.to_csv(path, index=False)
        print(f"labelled -> {path}: " + ", ".join(f"{k} {v/100:.0f}s" for k, v in pd.Series(act).value_counts().items()))


if __name__ == "__main__":
    main()
