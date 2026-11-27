/*
 * OCS Stale Session Audit Script — READ-ONLY DRY-RUN
 *
 * Usage:
 *   mongosh xcloud misc/tools/ocs-audit-stale-sessions.js
 *
 * Environment variables:
 *   OCS_STALE_AFTER_SECONDS  — threshold for "stale" (default: 3600)
 *   OCS_VERY_STALE_SECONDS   — threshold for "very_stale" (default: 86400)
 *
 * This script performs NO write operations. It only reads and reports.
 */

// ========== CONFIGURATION ==========

const STALE_SECONDS = parseInt(
    typeof OCS_STALE_AFTER_SECONDS !== 'undefined'
        ? OCS_STALE_AFTER_SECONDS : '3600', 10);
const VERY_STALE_SECONDS = parseInt(
    typeof OCS_VERY_STALE_SECONDS !== 'undefined'
        ? OCS_VERY_STALE_SECONDS : '86400', 10);

const NOW = new Date();

function ageClass(lastUpdate) {
    if (!lastUpdate) return 'unknown';
    var age = (NOW.getTime() - new Date(lastUpdate).getTime()) / 1000;
    if (age > VERY_STALE_SECONDS) return 'very_stale';
    if (age > STALE_SECONDS) return 'stale';
    if (age > 600) return 'suspect';
    return 'fresh';
}

function ageSeconds(lastUpdate) {
    if (!lastUpdate) return -1;
    return (NOW.getTime() - new Date(lastUpdate).getTime()) / 1000;
}

// ========== SECTION 1: ACTIVE SESSIONS ==========

print('\n========================================');
print('  1. ACTIVE GY SESSIONS');
print('========================================\n');

var activeSessions = [];
db.ocs_sessions.find({state: 'active'}).sort({started_at: 1}).forEach(function(s) {
    var last = s.last_update_at || s.started_at;
    var age_s = ageSeconds(last);
    var cls = ageClass(last);
    activeSessions.push({
        session_id: s.session_id,
        imsi: s.imsi,
        apn: s.apn,
        started_at: s.started_at,
        last_update_at: s.last_update_at,
        age_hours: Math.round(age_s / 3600 * 10) / 10,
        stale_class: cls,
        granted_total: Number(s.granted_total || 0),
        used_total: Number(s.used_total || 0),
        cc_request_number: s.cc_request_number
    });
});

activeSessions.forEach(function(s) {
    print('  ' + s.stale_class.padEnd(12) +
          ' imsi=' + s.imsi +
          ' apn=' + (s.apn || '?').padEnd(10) +
          ' age=' + s.age_hours + 'h' +
          ' granted=' + s.granted_total +
          ' used=' + s.used_total);
});

var freshCount = activeSessions.filter(function(s) { return s.stale_class === 'fresh'; }).length;
var suspectCount = activeSessions.filter(function(s) { return s.stale_class === 'suspect'; }).length;
var staleCount = activeSessions.filter(function(s) { return s.stale_class === 'stale'; }).length;
var veryStaleCount = activeSessions.filter(function(s) { return s.stale_class === 'very_stale'; }).length;

print('\n  Total active: ' + activeSessions.length);
print('  fresh: ' + freshCount + ', suspect: ' + suspectCount +
      ', stale: ' + staleCount + ', very_stale: ' + veryStaleCount);

// ========== SECTION 2: ACTIVE RESERVATIONS ==========

print('\n========================================');
print('  2. ACTIVE RESERVATIONS');
print('========================================\n');

var activeReservations = [];
db.ocs_reservations.find({state: 'active'}).forEach(function(r) {
    activeReservations.push({
        _id: r._id.toString(),
        session_id: r.session_id,
        imsi: r.imsi,
        reserved_octets: Number(r.reserved_octets || 0),
        used_octets: Number(r.used_octets || 0),
        created_at: r.created_at,
        updated_at: r.updated_at
    });
});

activeReservations.forEach(function(r) {
    print('  session=' + r.session_id +
          ' imsi=' + r.imsi +
          ' reserved=' + r.reserved_octets);
});

print('\n  Total active reservations: ' + activeReservations.length);

// ========== SECTION 3: ORPHAN / MISMATCH CHECKS ==========

print('\n========================================');
print('  3. ORPHAN & MISMATCH CHECKS');
print('========================================\n');

// 3a. Active sessions without reservation
var orphanSessions = [];
db.ocs_sessions.aggregate([
    {$match: {state: 'active'}},
    {$lookup: {from: 'ocs_reservations', localField: 'session_id',
               foreignField: 'session_id', as: 'res'}},
    {$match: {'res.0': {$exists: false}}}
]).forEach(function(d) {
    orphanSessions.push(d.session_id);
});

print('  Active sessions WITHOUT reservation: ' + orphanSessions.length);
orphanSessions.forEach(function(sid) { print('    ' + sid); });

// 3b. Active reservations without session
var orphanReservations = [];
db.ocs_reservations.aggregate([
    {$match: {state: 'active'}},
    {$lookup: {from: 'ocs_sessions', localField: 'session_id',
               foreignField: 'session_id', as: 'sess'}},
    {$match: {'sess.0': {$exists: false}}}
]).forEach(function(d) {
    orphanReservations.push({session_id: d.session_id, imsi: d.imsi});
});

print('\n  Active reservations WITHOUT session: ' + orphanReservations.length);
orphanReservations.forEach(function(r) {
    print('    session=' + r.session_id + ' imsi=' + r.imsi);
});

// 3c. Active reservations linked to closed sessions
var closedMismatch = [];
db.ocs_reservations.aggregate([
    {$match: {state: 'active'}},
    {$lookup: {from: 'ocs_sessions', localField: 'session_id',
               foreignField: 'session_id', as: 'sess'}},
    {$unwind: '$sess'},
    {$match: {'sess.state': 'closed'}}
]).forEach(function(d) {
    closedMismatch.push(d.session_id);
});

print('\n  Active reservations linked to CLOSED session: ' + closedMismatch.length);
closedMismatch.forEach(function(sid) { print('    ' + sid); });

// 3d. Duplicate active reservations per session
var duplicates = [];
db.ocs_reservations.aggregate([
    {$match: {state: 'active'}},
    {$group: {_id: '$session_id', count: {$sum: 1},
              total_reserved: {$sum: '$reserved_octets'}}},
    {$match: {count: {$gt: 1}}}
]).forEach(function(d) {
    duplicates.push({session_id: d._id, count: d.count, total: Number(d.total_reserved)});
});

print('\n  Duplicate active reservations (same session): ' + duplicates.length);
duplicates.forEach(function(d) {
    print('    session=' + d.session_id + ' count=' + d.count + ' total=' + d.total);
});

// ========== SECTION 4: BALANCE INVARIANTS ==========

print('\n========================================');
print('  4. BALANCE INVARIANTS');
print('========================================\n');

var balanceErrors = [];
db.ocs_balances.find({}).sort({imsi: 1}).forEach(function(b) {
    var total = Number(b.data_total || 0);
    var used = Number(b.data_used || 0);
    var reserved = Number(b.data_reserved || 0);
    var available = Number(b.data_available || 0);
    var calc = used + reserved + available;
    var diff = total - calc;
    var ok = (diff === 0);

    var resMatch = true;
    var activeRes = db.ocs_reservations.find({imsi: b.imsi, state: 'active'}).toArray();
    var resSum = 0;
    activeRes.forEach(function(r) { resSum += Number(r.reserved_octets || 0); });
    if (reserved !== resSum) resMatch = false;

    if (!ok || !resMatch) {
        balanceErrors.push({
            imsi: b.imsi,
            data_total: total,
            data_used: used,
            data_reserved: reserved,
            data_available: available,
            calculated: calc,
            diff: diff,
            invariant_ok: ok,
            reservation_match: resMatch,
            active_reservation_sum: resSum
        });
    }

    var status = ok ? 'OK' : 'ERROR';
    var resStatus = resMatch ? '' : ' RESERVATION_MISMATCH(balance=' + reserved + ',sum=' + resSum + ')';
    print('  ' + b.imsi + ' invariant=' + status +
          ' total=' + total + ' used=' + used +
          ' reserved=' + reserved + ' available=' + available +
          ' diff=' + diff + resStatus);
});

if (balanceErrors.length > 0) {
    print('\n  ERRORS FOUND: ' + balanceErrors.length);
} else {
    print('\n  All invariants OK');
}

// ========== SECTION 5: DRY-RUN CLEANUP ESTIMATE ==========

print('\n========================================');
print('  5. DRY-RUN CLEANUP ESTIMATE');
print('========================================\n');

var releaseByImsi = {};
var totalReleaseBytes = 0;

activeSessions.forEach(function(s) {
    if (s.stale_class === 'very_stale' || s.stale_class === 'stale') {
        var res = db.ocs_reservations.findOne({session_id: s.session_id, state: 'active'});
        if (res) {
            var bytes = Number(res.reserved_octets || 0);
            totalReleaseBytes += bytes;
            releaseByImsi[s.imsi] = (releaseByImsi[s.imsi] || 0) + bytes;
            print('  WOULD_RELEASE session=' + s.session_id +
                  ' imsi=' + s.imsi + ' bytes=' + bytes);
        }
    }
});

print('\n  Total sessions to close: ' +
      activeSessions.filter(function(s) {
          return s.stale_class === 'very_stale' || s.stale_class === 'stale';
      }).length);
print('  Total bytes to release: ' + totalReleaseBytes);

Object.keys(releaseByImsi).forEach(function(imsi) {
    var bal = db.ocs_balances.findOne({imsi: imsi});
    if (bal) {
        var curReserved = Number(bal.data_reserved || 0);
        var curAvailable = Number(bal.data_available || 0);
        var newReserved = curReserved - releaseByImsi[imsi];
        var newAvailable = curAvailable + releaseByImsi[imsi];
        print('  ' + imsi +
              ': reserved ' + curReserved + ' -> ' + newReserved +
              ', available ' + curAvailable + ' -> ' + newAvailable);
    }
});

// ========== SUMMARY ==========

print('\n========================================');
print('  SUMMARY');
print('========================================\n');

print('  ACTIVE_SESSIONS:        ' + activeSessions.length);
print('  STALE_SESSIONS:         ' + (staleCount + veryStaleCount));
print('  VERY_STALE_SESSIONS:    ' + veryStaleCount);
print('  ACTIVE_RESERVATIONS:    ' + activeReservations.length);
print('  ORPHAN_SESSIONS:        ' + orphanSessions.length);
print('  ORPHAN_RESERVATIONS:    ' + orphanReservations.length);
print('  DUPLICATE_RESERVATIONS: ' + duplicates.length);
print('  BALANCE_ERRORS:         ' + balanceErrors.length);
print('  DRY_RUN_RELEASE_BYTES:  ' + totalReleaseBytes);
print('  STALE_THRESHOLD:        ' + STALE_SECONDS + 's');
print('  VERY_STALE_THRESHOLD:   ' + VERY_STALE_SECONDS + 's');
print('');
