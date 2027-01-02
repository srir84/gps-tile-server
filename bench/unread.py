#!/usr/bin/env python3
"""unread.py: which answers a server should give up when those that wait for their clients fill its memory (step 52).

    python3 bench/unread.py

Simulates 100 seconds of clients that read slowly, steadily or not at all, with two rules: give up the oldest answer, or do as may_wait() in src/server.c does. Prints a table of what happened
to the honest clients: how many answers they got whole, how many were broken off, and how many were refused before they began. It needs nothing but Python, and the same numbers come each time.
"""
import collections
import random

MB, MOST, TIME, STEP, SECONDS = 1e6, 512 * 2.0 ** 20, 60.0, 0.05, 100
LATE = 0.1  # seconds until a client has the first bytes of its answer
# How much of an answer the server's system takes at once, and how much the client's system takes although its program reads nothing (measured on macOS; less than a Linux machine takes over a network)
SYSTEMS = {"macOS": (0.4 * MB, 0.4 * MB), "Linux": (0.1 * MB, 0.1 * MB)}


class Kind(collections.namedtuple("Kind", "name clients size speed each_second begins again", defaults=(0, None, 0.0, 1.0))):
    """So many clients, each of which asks anew when it has its answer, and after `again` seconds if it got none; or if `each_second` is given, so many new ones a second, each with one question."""


PHONES = Kind("0.6 MB at 60 KB/s", 100, 0.6 * MB, 60e3)
LARGE, MIDDLE = Kind("12 MB at 2 MB/s", 5, 12 * MB, 2e6), Kind("3 MB at 0.3 MB/s", 20, 3 * MB, 0.3e6)
CASES = {
    "50 clients read nothing of 12 MB": (PHONES, Kind(None, 50, 12 * MB, 0.0, begins=5.0, again=0.1)),
    "50 clients read 12 MB at 1 KB/s": (PHONES, Kind(None, 50, 12 * MB, 1e3, begins=5.0, again=0.1)),
    "50 clients read nothing of 12 MB, and there are more honest ones": (PHONES, MIDDLE, LARGE, Kind(None, 50, 12 * MB, 0.0, begins=5.0, again=0.1)),
    "850 clients read nothing of 0.7 MB": (PHONES, Kind("3 MB at 1 MB/s", 10, 3 * MB, 1e6), Kind(None, 850, 0.7 * MB, 0.0, begins=5.0, again=0.1)),
    "200 clients read nothing of 3.3 MB": (PHONES, MIDDLE, LARGE, Kind(None, 200, 3.3 * MB, 0.0, begins=5.0, again=0.1)),
    "all are honest, and a few too many": (Kind("3 MB at 0.5 MB/s, 37 a second", 0, 3 * MB, 0.5e6, 37.0),),
    "all are honest, and far too many": (Kind("3 MB at 0.5 MB/s, 300 clients", 300, 3 * MB, 0.5e6),),
    "the same, and some ask for more": (Kind("3 MB at 0.5 MB/s, 300 clients", 300, 3 * MB, 0.5e6), Kind("12 MB at 2 MB/s, 20 clients", 20, 12 * MB, 2e6)),
}


class Answer:
    def __init__(self, kind, now, system):
        self.kind, self.began, (self.server_keeps, self.client_keeps) = kind, now, system

    def taken(self, now):
        """What the client has, or its system."""
        at_once = self.client_keeps if self.kind.speed < 2e3 else 0.0
        return min(self.kind.size, self.kind.speed * (now - self.began - LATE) + at_once) if now - self.began >= LATE else 0.0

    def is_sent(self, now):
        """The server has nothing left of it: the system has the rest."""
        return self.taken(now) + self.server_keeps >= self.kind.size

    def hurry(self, now):
        """How large an answer is that would have to be read as fast from its start as this one from now on; 0 if its client is not behind (by a fiftieth of the time)."""
        left, rest = self.kind.size - self.taken(now), 1.0 - (now - self.began) / TIME
        return left / max(rest, 1e-9) if left > self.kind.size * (rest + 0.02) else 0.0


def oldest(waiting, new, now):
    return min(waiting, key=lambda answer: answer.began)


def server(waiting, new, now):
    behind = [answer for answer in waiting if answer.hurry(now) > 1.1 * new.kind.size]
    enough = sum(answer.kind.size for answer in waiting) + new.kind.size - sum(answer.kind.size for answer in behind) <= MOST
    return max(behind, key=lambda answer: answer.hurry(now)) if enough else new


def simulate(rule, kinds, system):
    dice, waiting, counts, memory, now = random.Random(1), [], collections.defaultdict(collections.Counter), 0.0, 0.0
    due = [(kind.begins + dice.random(), kind) for kind in kinds for _ in range(kind.clients)]
    due += [(k / kind.each_second, kind) for kind in kinds if kind.each_second for k in range(int(SECONDS * kind.each_second))]
    while now < SECONDS:
        now += STEP

        def ends(answer, how):
            counts[answer.kind.name][how] += 1
            if not answer.kind.each_second:
                due.append((now + (0.02 if how == "whole" else answer.kind.again), answer.kind))

        for answer in [a for a in waiting if a.is_sent(now) or now - a.began > TIME]:
            waiting.remove(answer)
            memory -= answer.kind.size
            ends(answer, "whole" if answer.is_sent(now) else "broken off")
        come, due = [kind for at, kind in due if at <= now], [one for one in due if one[0] > now]
        dice.shuffle(come)
        for new in [Answer(kind, now, system) for kind in come]:
            while memory + new.kind.size > MOST:
                gone = rule(waiting, new, now)
                ends(gone, "refused" if gone is new else "broken off")
                if gone is new:
                    break
                waiting.remove(gone)
                memory -= gone.kind.size
            else:
                waiting.append(new)
                memory += new.kind.size
    return counts


if __name__ == "__main__":
    print("| Who reads badly | Honest clients read | " + " | ".join(f"{system}, {rule}" for system in SYSTEMS for rule in ("oldest first", "this server")) + " |\n|---|---|---:|---:|---:|---:|")
    for what, kinds in CASES.items():
        results = [simulate(rule, kinds, system) for system in SYSTEMS.values() for rule in (oldest, server)]
        for kind in kinds:
            if kind.name is not None:
                cells = [" / ".join(f"{result[kind.name][how]:,}" for how in ("whole", "broken off", "refused")) for result in results]
                print(f"| {what} | {kind.name} | " + " | ".join(cells) + " |", flush=True)
                what = ""
