// SPDX-License-Identifier: GPL-3.0
pragma solidity ^0.8.0;

import "registry/RegistryBase.sol";

/// @notice The registry of the server's local EVM, never deployed to a chain. Next to its own
/// publications it holds replicas of chain entities, which the owner (the server) registers only
/// after verifying their complete executable graph. A replica shadows the local entry of its name
/// until selectLocal restores that entry.
contract LocalRegistry is RegistryBase
{
    mapping(bytes32 => Entry) private _localEntries;
    mapping(bytes32 => bool) private _replicaSelected;

    function registerReplica(EntityKind kind, string calldata name, address entity, address author) external isOwner
    {
        if(entity.code.length == 0) revert EmptyRuntimeCode();
        bytes32 key = _key(kind, name);
        if(!_replicaSelected[key])
        {
            _localEntries[key] = _entries[key];
            _replicaSelected[key] = true;
        }
        _entries[key] = Entry(entity, author);
    }

    function selectLocal(EntityKind kind, string calldata name) external isOwner returns(address)
    {
        bytes32 key = _key(kind, name);
        if(_replicaSelected[key])
        {
            _entries[key] = _localEntries[key];
            delete _localEntries[key];
            delete _replicaSelected[key];
        }
        return _entries[key].entity;
    }
}
