## ADDED Requirements

### Requirement: Single runtime owner
The client SHALL delegate kernel-owned execution and storage to GameSproutCodex while retaining project authorization, billing and acceptance.

#### Scenario: Resuming a conversation
- **WHEN** the application reloads an existing task
- **THEN** native results are not submitted again or mirrored into a second general transcript

#### Scenario: Host-scheduled work
- **WHEN** queued work or a child task is interrupted
- **THEN** a second submission or privilege expansion cannot result from a restart

#### Scenario: Model and project boundaries
- **WHEN** a provider, model or project changes
- **THEN** no unrelated memory, skill payload, review permission or billable background request is introduced

#### Scenario: Recovery after a tool failure
- **WHEN** a tool call is rejected or an earlier result is replayed
- **THEN** correction rights are checked once and native execution evidence is authoritative
