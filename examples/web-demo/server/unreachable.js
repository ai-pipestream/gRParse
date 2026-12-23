// What a status answers for a service that is down.
"use strict";

// Every unreachable payload names why, so a tab that is down for want of
// its contract ("proto unavailable: ...") reads differently from one whose
// server refused the dial ("14 UNAVAILABLE: ..."); the pages ignore the
// field and only follow `reachable`.
function unreachable(fallback, error) {
  const message = error && error.message ? error.message : String(error || "deadline");
  return { ...fallback, error: message };
}

module.exports = { unreachable };
