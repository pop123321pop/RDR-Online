# Contributing

## Comments, docs, log text and commit messages: technical only
- Say what the code does and why (the bug, the timing, the protocol rule). Nothing else.
- No people: no names, handles or nicknames of contributors, testers or tools that wrote code.
- No quotes of what somebody asked for or said, no moods, no project backstory.
- No chat or meeting dates and times (a version number such as v57 is fine).
- No internal IDs that point to files outside this repository (decision, run, ticket or task numbers).
- No e-mail addresses, home or server IP addresses, host names, personal folder paths or keys.
  Use 192.0.2.x / 198.51.100.x / 203.0.113.x, private ranges or relay.example.com in examples and tests.
- Credit upstream code (TGP482 RDR-XBERecomp / XboxXBE-Recomp) in README.md, not in comments.

## Code
- Commits are small and describe the behaviour change in the first line.
- Run the unit tests in src/tests and `python3 tools/relay/test_room_relay.py` before a commit.

Maintainers may run a local commit check that refuses the items above; its word list is not part of the repository.
