// SPDX-License-Identifier: MIT
pragma solidity ^0.8.26;

// Local demonstration. No custody, tokens, production addresses or real funds.
contract Voice {
    uint256 private immutable interval;
    constructor(uint256 distance) { interval = distance; }
    function play(uint256 pitch) external view returns (uint256) { return pitch + interval; }
}

contract Score {
    Voice public first;
    event Chosen(address indexed target);
    constructor(Voice initial) { first = initial; emit Chosen(address(initial)); }

    // Intentionally no event on changes. Tests what a watcher can infer from incomplete logs.
    function select(Voice voice) external { first = voice; }

    function read(uint256 pitch, Voice guest) external view returns (uint256 value) {
        value = first.play(pitch);
        if (pitch >= 64) value += guest.play(pitch);
    }
}

contract Stage {
    uint256 public last;
    function perform(Score score, uint256 pitch, Voice guest) external {
        last = score.read(pitch, guest);
    }
}
