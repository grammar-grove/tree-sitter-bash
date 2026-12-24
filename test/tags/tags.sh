#!/usr/bin/env bash

ROOT=/srv
# <- definition.variable
export STAGE=prod
#      ^ definition.variable
readonly LIMIT=3
#        ^ definition.constant
LEFT=1 RIGHT=2
# <- definition.variable
#      ^ definition.variable

greet() {
# <- definition.function
  local name=$1
  printf '%s' "$name"
# ^ reference.call
}

function stop {
#        ^ definition.function
  greet bye
# ^ reference.call
}
