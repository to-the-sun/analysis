"""Answers one question: do these two syllables rhyme?

Two methods, either can be called: ``rhymes_by_vowel`` compares the vowel
sounds locally, ``rhymes_by_jev`` asks the Jev API. The bots call ``rhymes``,
which is currently the Jev method.
"""

import logging

import requests

try:
    from transcription.jev_api import DEFAULT_JEV_MODEL, DEFAULT_TYPESAFE_API_URL, get_jev_api_key
except ImportError:
    from jev_api import DEFAULT_JEV_MODEL, DEFAULT_TYPESAFE_API_URL, get_jev_api_key

logger = logging.getLogger("rhyme")

RHYME_THRESHOLD = 0.5

QUESTION = (
    "Do these two syllables rhyme? Judge mostly by the vowel sound: the same vowel "
    "sound rhymes even when the consonants differ. The consonants can help a rhyme a "
    "little, but they do not decide it."
)

_answers = {}


def rhymes_by_vowel(syl_a, syl_b):
    v_a = syl_a.get("vowel")
    return bool(v_a) and v_a == syl_b.get("vowel") and (
        syl_a.get("word", "").strip().lower() != syl_b.get("word", "").strip().lower()
    )


def _describe(syl):
    return f'"{syl.get("syllable", "")}" of "{syl.get("word", "")}", vowel sound {syl["vowel"]}'


def _ask_jev(syl_a, syl_b):
    key = get_jev_api_key()
    if not key:
        logger.error("TypeSafe Jev API key not found. Cannot ask whether syllables rhyme.")
        return False

    state = f"{_describe(syl_a)} / {_describe(syl_b)}"
    payload = {
        "state": state,
        "model": DEFAULT_JEV_MODEL,
        "questions": {"rhymes": {"type": "noul", "instructions": QUESTION}},
    }

    try:
        response = requests.post(
            DEFAULT_TYPESAFE_API_URL,
            headers={"Authorization": f"Bearer {key}", "Content-Type": "application/json"},
            json=payload,
            timeout=10,
        )
        response.raise_for_status()
        score = response.json().get("answers", {}).get("rhymes", {}).get("noul", 0.0)
        return float(score) >= RHYME_THRESHOLD
    except Exception as e:
        logger.error(f"Error asking Jev whether {state} rhyme: {e}")
        return False


def rhymes_by_jev(syl_a, syl_b):
    if not (syl_a.get("vowel") and syl_b.get("vowel")):
        return False

    word_a = syl_a.get("word", "").strip().lower()
    word_b = syl_b.get("word", "").strip().lower()
    if not word_a or not word_b or word_a == word_b:
        return False

    key = (word_a, word_b, syl_a["vowel"], syl_b["vowel"])
    if key not in _answers:
        _answers[key] = _ask_jev(syl_a, syl_b)
    return _answers[key]


rhymes = rhymes_by_jev
