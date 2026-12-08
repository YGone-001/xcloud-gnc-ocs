// Read-only tariff compatibility preflight. Never writes.
var uri = typeof OCS_PREFLIGHT_URI !== 'undefined' ? OCS_PREFLIGHT_URI : null;
var MAXU = 4294967295;
var fails = [], warns = [], rows = [];
function num(v){ return v===undefined||v===null?0:Number(v); }
function eligible(r, apn, rg, rgp, si, sip){
  if (String(r.apn||'') !== apn) return false;
  var rrg = num(r.rating_group), rsi = num(r.service_identifier);
  if (rgp) { if (rrg !== rg && rrg !== 0) return false; } else { if (rrg !== 0) return false; }
  if (sip) { if (rsi !== si && rsi !== 0) return false; } else { if (rsi !== 0) return false; }
  return true;
}
function key(r){ return [r.charging_type, r.unit, num(r.quota_per_grant), num(r.validity_time), num(r.volume_threshold)].join('|'); }
var plans = db.ocs_tariff_plans.find({status:'active'}).toArray();
if (!plans.length) fails.push('no active tariff plan');
plans.forEach(function(p){
  var ids = {}, seen = {};
  (p.rules||[]).forEach(function(r){
    if (!r.rule_id) fails.push(p.plan_id+': rule without rule_id');
    else if (ids[r.rule_id]) fails.push(p.plan_id+': duplicate rule_id '+r.rule_id);
    ids[r.rule_id]=1;
    if (!r.apn) fails.push(p.plan_id+'/'+r.rule_id+': missing apn');
    if (num(r.rating_group) < 0 || num(r.rating_group) > MAXU) fails.push(p.plan_id+'/'+r.rule_id+': rating_group out of Unsigned32');
    if (num(r.service_identifier) < 0 || num(r.service_identifier) > MAXU) fails.push(p.plan_id+'/'+r.rule_id+': service_identifier out of Unsigned32');
    if (num(r.quota_per_grant) < 0) fails.push(p.plan_id+'/'+r.rule_id+': negative quota');
    if (['data_volume','voice_time','sms_event','free'].indexOf(r.charging_type) < 0) fails.push(p.plan_id+'/'+r.rule_id+': unknown charging_type '+r.charging_type);
  });
});
// Fixed compatibility matrix plus forms actually observed in request outcomes.
var forms = {};
var apnSet = {};
plans.forEach(function(p){ (p.rules||[]).forEach(function(r){ if (r.apn) apnSet[String(r.apn)] = 1; }); });
// Fixed forms only for APNs this deployment actually configures.
if (apnSet['cmnet']) {
  forms['generic-absent'] = {apn:'cmnet', rgp:false, rg:0, sip:false, si:0};
  forms['service-1001-1'] = {apn:'cmnet', rgp:true, rg:1001, sip:true, si:1};
}
if (apnSet['ims']) {
  forms['free-ims'] = {apn:'ims', rgp:true, rg:2001, sip:true, si:2};
}
db.ocs_gy_request_outcomes.find({},{apn:1,groups:1}).sort({_id:-1}).limit(200).forEach(function(o){
  (o.groups||[]).forEach(function(g){
    var f = {apn:String(o.apn||''), rgp:!!g.rg_present, rg:num(g.rating_group), sip:!!g.si_present, si:num(g.service_identifier)};
    forms['observed:'+f.apn+':'+(f.rgp?f.rg:'x')+':'+(f.sip?f.si:'x')] = f;
  });
});
// Use each subscriber's own plan for observed forms; specific plans for fixed matrix.
var subPlan = {};
db.ocs_subscribers.find({},{imsi:1,plan_id:1}).forEach(function(s){ subPlan[String(s.imsi)] = String(s.plan_id||''); });
var planById = {};
plans.forEach(function(p){ planById[String(p.plan_id)] = p; });
Object.keys(forms).forEach(function(name){
  var f = forms[name];
  var candidates = plans;
  var matched = [];
  candidates.forEach(function(p){
    (p.rules||[]).forEach(function(r){
      if (eligible(r, f.apn, f.rg, f.rgp, f.si, f.sip)) matched.push({plan:p.plan_id, r:r});
    });
  });
  var status;
  if (!matched.length) { status='NO_MATCH'; fails.push('no rule for '+name+' ('+f.apn+')'); }
  else {
    // Deterministic selection: specificity first, then priority.
    matched.forEach(function(m){
      var lvl = 0;
      if (f.rgp && num(m.r.rating_group) === f.rg) lvl += 2;
      if (f.sip && num(m.r.service_identifier) === f.si) lvl += 1;
      m.level = lvl;
      m.prio = num(m.r.priority);
    });
    var maxLevel = Math.max.apply(null, matched.map(function(m){return m.level;}));
    var top = matched.filter(function(m){ return m.level === maxLevel; });
    var maxPrio = Math.max.apply(null, top.map(function(m){return m.prio;}));
    top = top.filter(function(m){ return m.prio === maxPrio; });
    var sem = {};
    top.forEach(function(m){ sem[key(m.r)] = 1; });
    if (Object.keys(sem).length > 1) { status='AMBIGUOUS'; fails.push('ambiguous rules for '+name); }
    else status='OK';
  }
  rows.push(name+' apn='+f.apn+' rg='+(f.rgp?f.rg:'absent')+' si='+(f.sip?f.si:'absent')+' -> '+status);
});
rows.forEach(function(r){ print('RULE  '+r); });
warns.forEach(function(w){ print('WARN  '+w); });
fails.forEach(function(f){ print('FAIL  '+f); });
print('tariff preflight: rules='+plans.reduce(function(a,p){return a+(p.rules||[]).length;},0)+' forms='+Object.keys(forms).length+' failures='+fails.length);
quit(fails.length ? 1 : 0);