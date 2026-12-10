"""Answers one question: do these two syllables rhyme?

``rhymes(a, b)`` takes two syllable records (dicts with ``vowel`` and ``word``)
and returns a bool. The method behind it is swapped with ``use()``; the bots
currently ask the Jev API, and ``use(rhymes_by_vowel)`` compares the vowels
locally again.
"""

try:
    from transcription import jev_rhyme
except ImportError:
    import jev_rhyme


def rhymes_by_vowel(syl_a, syl_b):
    return syl_a["vowel"] == syl_b["vowel"] and (
        syl_a.get("word", "").strip().lower() != syl_b.get("word", "").strip().lower()
    )


def use(method):
    global _method
    _method = method


def rhymes(syl_a, syl_b):
    if not (syl_a.get("vowel") and syl_b.get("vowel")):
        return False
    return _method(syl_a, syl_b)


_method = jev_rhyme.rhymes
