// SPDX-License-Identifier: Apache-2.0

'use strict';
'require dom';
'require poll';
'require rpc';
'require view';

var callHwStatus = rpc.declare({
	object: 'luci.an7581-hw',
	method: 'status',
	expect: {}
});

function formatBytes(bytes) {
	var v = Number(bytes) || 0;
	var units = [ 'B', 'KiB', 'MiB', 'GiB', 'TiB' ];
	var idx = 0;

	while (v >= 1024 && idx < units.length - 1) {
		v /= 1024;
		idx++;
	}

	if (idx === 0)
		return Math.round(v) + ' ' + units[idx];

	return v.toFixed(v >= 100 ? 1 : 2) + ' ' + units[idx];
}

function formatCount(num) {
	var v = Number(num) || 0;

	if (v >= 1000000000)
		return (v / 1000000000).toFixed(2) + 'G';
	if (v >= 1000000)
		return (v / 1000000).toFixed(1) + 'M';
	if (v >= 1000)
		return (v / 1000).toFixed(1) + 'K';

	return String(Math.round(v));
}

function formatPps(pps) {
	var v = Number(pps) || 0;

	if (v >= 1000000)
		return (v / 1000000).toFixed(2) + ' Mpps';
	if (v >= 1000)
		return (v / 1000).toFixed(1) + ' Kpps';

	return Math.round(v) + ' pps';
}

function formatCpuFreq(mhz) {
	var v = Number(mhz) || 1200;

	if (v >= 1000)
		return (v / 1000).toFixed(v % 1000 === 0 ? 0 : 1) + 'GHz';

	return v + 'MHz';
}

function formatMbps(mbps) {
	var v = Number(mbps);

	if (isNaN(v) || v < 0)
		return '0.00 Mbps';
	if (v >= 1000)
		return v.toFixed(0) + ' Mbps';
	if (v >= 100)
		return v.toFixed(1) + ' Mbps';

	return v.toFixed(2) + ' Mbps';
}

function calcRateMbps(prevBytes, currBytes, dtSec) {
	if (prevBytes == null || currBytes == null || !dtSec || dtSec <= 0)
		return 0;

	var diff = currBytes - prevBytes;

	if (diff < 0)
		return 0;

	return (diff * 8) / (dtSec * 1000000);
}

function calcDeltaRate(prevVal, currVal, dtSec) {
	if (prevVal == null || currVal == null || !dtSec || dtSec <= 0)
		return 0;

	var diff = currVal - prevVal;

	return diff > 0 ? (diff / dtSec) : 0;
}

function calcPercent(val, cap, minActive) {
	if (!cap || cap <= 0 || val == null || val < 0)
		return 0;

	var pct = (val / cap) * 100;

	if (minActive && val >= minActive && pct < 1)
		pct = 1;
	if (pct > 100)
		pct = 100;

	return Math.round(pct);
}

function barFillClass(pct, idx) {
	if (pct >= 85)
		return 'an7581-hw-fill-danger';
	if (pct >= 65)
		return 'an7581-hw-fill-warning';

	return idx % 2 === 0 ? 'an7581-hw-fill-primary' : 'an7581-hw-fill-success';
}

function calcDbmFromRaw(raw) {
	if (raw == null || raw <= 0)
		return null;

	/* SFF-8472 optical power unit: 0.1 uW = 0.0001 mW */
	var mw = raw * 0.0001;

	if (mw <= 0)
		return null;

	return 10 * Math.log(mw) / Math.LN10;
}

function calcCpuPercent(prev, curr) {
	if (!prev || !curr)
		return null;

	var dt = curr.total - prev.total;
	var di = curr.idle - prev.idle;

	if (dt <= 0)
		return 0;

	var pct = ((dt - di) / dt) * 100;

	if (pct < 0)
		pct = 0;
	if (pct > 100)
		pct = 100;

	return Math.round(pct);
}

function calcPpeRates(prevPpe, currPpe, dtSec) {
	if (!prevPpe || !currPpe || !dtSec || dtSec <= 0)
		return { dn: 0, up: 0, lan: 0, lanRx: 0, lanTx: 0 };

	var dn = calcRateMbps(prevPpe.wan_rx_bytes, currPpe.wan_rx_bytes, dtSec);
	var up = calcRateMbps(prevPpe.wan_tx_bytes, currPpe.wan_tx_bytes, dtSec);
	var lanRx = calcRateMbps(prevPpe.lan_rx_bytes, currPpe.lan_rx_bytes, dtSec);
	var lanTx = calcRateMbps(prevPpe.lan_tx_bytes, currPpe.lan_tx_bytes, dtSec);
	var lan = Math.max(lanRx, lanTx);

	if (dn > 0.1 || up > 0.1) {
		var excess = Math.max(0, (lanRx + lanTx) - (dn + up));
		lan = Math.min(lan, excess > 0 ? excess : 0);
	}

	return {
		dn: dn,
		up: up,
		lan: lan,
		lanRx: lanRx,
		lanTx: lanTx
	};
}

function calcRingDelta(prevRing, currRing, dtSec) {
	if (!prevRing || !currRing || !dtSec || dtSec <= 0)
		return 0;

	var count = currRing.count || 2048;
	var diff = (currRing.cpu_idx - prevRing.cpu_idx + count) % count;

	return diff / dtSec;
}

function formatPonMode(mode) {
	switch (mode) {
	case 'xgpon':
		return 'XG-PON 10G/2.5G';
	case 'xgspon':
		return 'XGS-PON 10G/10G';
	case 'gpon':
		return 'GPON 2.5G/1.25G';
	case 'epon-10g-10g':
		return '10G-EPON 10G/10G';
	case 'epon-10g-1g':
		return '10G-EPON 10G/1G';
	case 'epon-1g':
		return 'EPON 1G/1G';
	case 'none':
	case '':
		return _('Not active');
	default:
		return mode;
	}
}

function getOnuBadge(optical) {
	if (!optical || !optical.available)
		return { text: _('Unavailable'), cls: 'an7581-hw-badge-muted' };

	if (!optical.optical_signal)
		return { text: _('No optical signal'), cls: 'an7581-hw-badge-danger' };

	var stateName = optical.onu_state_name || '';

	if (stateName === 'O5' || optical.service_ready)
		return { text: _('O5 Online'), cls: 'an7581-hw-badge-success' };

	if (stateName === 'O7')
		return { text: 'O7', cls: 'an7581-hw-badge-danger' };

	if (stateName)
		return { text: stateName, cls: 'an7581-hw-badge-warning' };

	return { text: _('Signal OK'), cls: 'an7581-hw-badge-primary' };
}

function getOpticalMetrics(optical) {
	var rxDbm = null;
	var txDbm = null;
	var tempC = null;
	var voltV = null;

	if (optical && optical.diag_ok) {
		rxDbm = optical.rx_dbm != null ? optical.rx_dbm : calcDbmFromRaw(optical.rx_pwr_raw);
		txDbm = optical.tx_dbm != null ? optical.tx_dbm : calcDbmFromRaw(optical.tx_pwr_raw);
		tempC = optical.temp_c != null ? optical.temp_c :
			(optical.temp_raw != null ? optical.temp_raw / 256.0 : null);
		voltV = optical.voltage_v != null ? optical.voltage_v :
			(optical.voltage_raw != null ? optical.voltage_raw / 10000.0 : null);
	}

	return {
		rxDbm: rxDbm,
		txDbm: txDbm,
		tempC: tempC,
		voltV: voltV
	};
}

function rxBarPercent(rxDbm) {
	if (rxDbm == null)
		return 0;

	/* Map -30 dBm .. -8 dBm to 0 .. 100% */
	var pct = ((rxDbm - (-30)) / 22) * 100;

	if (pct < 4)
		pct = 4;
	if (pct > 100)
		pct = 100;

	return Math.round(pct);
}

function rxBarColorClass(rxDbm) {
	if (rxDbm == null)
		return 'an7581-hw-fill-primary';
	if (rxDbm < -27 || rxDbm > -7)
		return 'an7581-hw-fill-danger';
	if (rxDbm < -24 || rxDbm > -9)
		return 'an7581-hw-fill-warning';

	return 'an7581-hw-fill-success';
}

function renderEngineBar(label, pct, idx, sampling) {
	var barWidth = sampling ? 0 : pct;

	return E('div', { 'class': 'an7581-hw-core-row an7581-hw-mono' }, [
		E('span', { 'class': 'an7581-hw-core-label' }, label),
		E('div', { 'class': 'an7581-hw-track' }, [
			E('div', {
				'class': 'an7581-hw-fill ' + barFillClass(barWidth, idx),
				'style': 'width:' + barWidth + '%'
			})
		]),
		E('span', { 'class': 'an7581-hw-core-pct' }, sampling ? '--' : (pct + '%'))
	]);
}

function renderKpiSection(data, prev, dtSec) {
	var sampling = !prev || !dtSec || dtSec <= 0;
	var cpu = data.cpu || {};
	var cores = Array.isArray(cpu.cores) ? cpu.cores : [];
	var temps = Array.isArray(cpu.temps) ? cpu.temps : [];
	var prevCpu = prev ? (prev.cpu || {}) : null;
	var prevCoresMap = {};

	if (prevCpu && Array.isArray(prevCpu.cores)) {
		prevCpu.cores.forEach(function(c) {
			prevCoresMap[c.id] = c;
		});
	}

	var totalCpuPct = calcCpuPercent(prevCpu ? prevCpu.total : null, cpu.total);
	var coreRows = cores.map(function(core, idx) {
		var pct = calcCpuPercent(prevCoresMap[core.id], core);
		var barWidth = pct != null ? pct : 0;

		return E('div', { 'class': 'an7581-hw-core-row an7581-hw-mono' }, [
			E('span', { 'class': 'an7581-hw-core-label' }, 'CPU' + core.id),
			E('div', { 'class': 'an7581-hw-track' }, [
				E('div', {
					'class': 'an7581-hw-fill ' + barFillClass(barWidth, idx),
					'style': 'width:' + barWidth + '%'
				})
			]),
			E('span', { 'class': 'an7581-hw-core-pct' }, pct != null ? (pct + '%') : '--')
		]);
	});

	if (coreRows.length === 0)
		coreRows.push(E('div', { 'class': 'an7581-hw-muted' }, _('No CPU core data')));

	var cpuTempC = (cpu.temp_c != null) ? Number(cpu.temp_c) : null;
	var cpuTempBadge = null;

	if (cpuTempC != null && !isNaN(cpuTempC)) {
		var cpuTempBadgeCls = cpuTempC >= 80 ? 'an7581-hw-badge-danger' :
			(cpuTempC >= 65 ? 'an7581-hw-badge-warning' : 'an7581-hw-badge-success');

		cpuTempBadge = E('span', { 'class': 'an7581-hw-badge an7581-hw-mono ' + cpuTempBadgeCls },
			cpuTempC.toFixed(1) + ' °C');
	}

	var loadArr = Array.isArray(cpu.load) ? cpu.load : [ 0, 0, 0 ];
	var loadStr = 'load: ' +
		Number(loadArr[0] || 0).toFixed(2) + ' ' +
		Number(loadArr[1] || 0).toFixed(2) + ' ' +
		Number(loadArr[2] || 0).toFixed(2);

	if (cpu.cpu_mhz && cpu.max_mhz && cpu.cpu_mhz !== cpu.max_mhz)
		loadStr += ' · ' + formatCpuFreq(cpu.cpu_mhz);

	var extraTemps = temps.filter(function(t) {
		return t && t.temp_c != null && t.kind !== 'cpu';
	});

	if (extraTemps.length > 0) {
		loadStr += ' · ' + extraTemps.map(function(t) {
			return t.label + ' ' + Number(t.temp_c || 0).toFixed(1) + '°C';
		}).join(' · ');
	}

	var cpuTopRight = [];

	if (cpuTempBadge)
		cpuTopRight.push(cpuTempBadge);
	cpuTopRight.push(E('span', { 'class': 'an7581-hw-mono' },
		totalCpuPct != null ? _('Total %d%%').format(totalCpuPct) : _('Sampling...')));

	var cpuTitleVal = (cpu.soc || 'AN7581') + ' · ' + (cores.length || 4) +
		'× A53 @ ' + formatCpuFreq(cpu.max_mhz || cpu.cpu_mhz);

	if (cpuTempC != null && !isNaN(cpuTempC))
		cpuTitleVal += ' · ' + cpuTempC.toFixed(1) + ' °C';

	var cpuCard = E('div', { 'class': 'an7581-hw-card' }, [
		E('div', { 'class': 'an7581-hw-card-top' }, [
			E('span', {}, _('SoC / CPU Load & Temp')),
			E('div', { 'class': 'an7581-hw-card-top-right' }, cpuTopRight)
		]),
		E('div', { 'class': 'an7581-hw-kpi-val' }, cpuTitleVal),
		E('div', { 'class': 'an7581-hw-core-grid' }, coreRows),
		E('div', { 'class': 'an7581-hw-muted an7581-hw-mono' }, loadStr)
	]);

	/* Optical KPI card */
	var optical = data.optical || {};
	var optBadge = getOnuBadge(optical);
	var optM = getOpticalMetrics(optical);
	var optMain = (optM.rxDbm != null ? optM.rxDbm.toFixed(2) + ' dBm' : '-- dBm') +
		' · ' + (optM.tempC != null ? optM.tempC.toFixed(1) + ' °C' : '-- °C');
	var txStr = optM.txDbm != null ?
		((optM.txDbm >= 0 ? '+' : '') + optM.txDbm.toFixed(2) + ' dBm') : '-- dBm';
	var voltStr = optM.voltV != null ? (optM.voltV.toFixed(2) + ' V') : '-- V';
	var optFooter = 'TX ' + txStr + ' · ' + voltStr;

	if (optical.bosa_vendor_pn)
		optFooter += ' · ' + optical.bosa_vendor_pn;

	var opticalCard = E('div', { 'class': 'an7581-hw-card' }, [
		E('div', { 'class': 'an7581-hw-card-top' }, [
			E('span', {}, _('RX Optical Power / Temp')),
			E('span', { 'class': 'an7581-hw-badge ' + optBadge.cls }, optBadge.text)
		]),
		E('div', { 'class': 'an7581-hw-kpi-val an7581-hw-mono' }, optMain),
		E('div', { 'class': 'an7581-hw-track' }, [
			E('div', {
				'class': 'an7581-hw-fill ' + rxBarColorClass(optM.rxDbm),
				'style': 'width:' + rxBarPercent(optM.rxDbm) + '%'
			})
		]),
		E('div', { 'class': 'an7581-hw-muted an7581-hw-mono' }, optFooter)
	]);

	/* Memory KPI card */
	var mem = data.memory || {};
	var totalKb = mem.total_kb || 0;
	var availKb = mem.available_kb || 0;
	var usedKb = totalKb > availKb ? (totalKb - availKb) : 0;
	var memPct = totalKb > 0 ? Math.round((usedKb / totalKb) * 100) : 0;
	var memBarCls = memPct >= 85 ? 'an7581-hw-fill-danger' :
		(memPct >= 70 ? 'an7581-hw-fill-warning' : 'an7581-hw-fill-primary');
	var ddrLabel = mem.ddr_mb ? _('Physical Memory (%d MB)').format(mem.ddr_mb) : _('Physical Memory');

	var memCard = E('div', { 'class': 'an7581-hw-card' }, [
		E('div', { 'class': 'an7581-hw-card-top' }, [
			E('span', {}, ddrLabel),
			E('span', { 'class': 'an7581-hw-mono' }, memPct + '%')
		]),
		E('div', { 'class': 'an7581-hw-kpi-val an7581-hw-mono' },
			Math.round(usedKb / 1024) + ' / ' + Math.round(totalKb / 1024) + ' MiB'),
		E('div', { 'class': 'an7581-hw-track' }, [
			E('div', {
				'class': 'an7581-hw-fill ' + memBarCls,
				'style': 'width:' + memPct + '%'
			})
		]),
		E('div', { 'class': 'an7581-hw-muted an7581-hw-mono' },
			_('Reserved %d MiB · Free %d MiB').format(
				mem.reserved_mb || 0,
				Math.round(availKb / 1024)
			))
	]);

	/* Dual-PPE & 98K NPU KPI card */
	var ppe = data.ppe || {};
	var prevPpe = prev ? (prev.ppe || null) : null;
	var wh = data.wifi_hw || {};
	var prevWh = prev ? (prev.wifi_hw || null) : null;
	var npuRx = wh.npu_rx || {};
	var wed = wh.wed || {};
	var ppeRates = calcPpeRates(prevPpe, ppe, dtSec);

	var txMsduPps = calcDeltaRate(
		prevWh ? ((prevWh.band0_tx_msdu || 0) + (prevWh.band1_tx_msdu || 0)) : null,
		(wh.band0_tx_msdu || 0) + (wh.band1_tx_msdu || 0),
		dtSec
	);

	var ppe0Pct = calcPercent(ppeRates.lan, 2500, 1);
	var ppe1Pct = calcPercent(ppeRates.dn + ppeRates.up, 2500, 1);
	var wedPct = calcPercent(txMsduPps, 150000, 50);
	var npu98Pct = calcPercent(ppeRates.lanTx + ppeRates.up, 2500, 1);

	var offloadActive = ppe.initialized && npuRx.started && wed.active;
	var offloadBadgeText = !ppe.available ? _('Unavailable') :
		(offloadActive ? _('PPE + NPU Active') :
			(ppe.initialized ? _('PPE Ready') : _('Disabled')));
	var offloadBadgeCls = !ppe.available ? 'an7581-hw-badge-muted' :
		(offloadActive ? 'an7581-hw-badge-success' :
			(ppe.initialized ? 'an7581-hw-badge-primary' : 'an7581-hw-badge-warning'));

	var avgOffloadPct = Math.round((ppe0Pct + ppe1Pct + wedPct + npu98Pct) / 4);
	var totalBytes = (ppe.wan_rx_bytes || 0) + (ppe.wan_tx_bytes || 0) +
		(ppe.lan_rx_bytes || 0) + (ppe.lan_tx_bytes || 0);
	var ppeFooter = _('Total ↓ %s · ↑ %s · LAN %s').format(
		formatBytes(ppe.wan_rx_bytes || 0),
		formatBytes(ppe.wan_tx_bytes || 0),
		formatBytes(Math.max(ppe.lan_rx_bytes || 0, ppe.lan_tx_bytes || 0))
	);

	var offloadCard = E('div', { 'class': 'an7581-hw-card' }, [
		E('div', { 'class': 'an7581-hw-card-top' }, [
			E('span', {}, _('Dual-PPE & 98K NPU Offload')),
			E('div', { 'class': 'an7581-hw-card-top-right' }, [
				E('span', { 'class': 'an7581-hw-badge ' + offloadBadgeCls }, offloadBadgeText),
				E('span', { 'class': 'an7581-hw-mono' },
					sampling ? _('Sampling...') : _('Total %d%%').format(avgOffloadPct))
			])
		]),
		E('div', { 'class': 'an7581-hw-kpi-val an7581-hw-mono' },
			_('%d× RV32 NPU @ %dMHz + %d× PPE + WED%d').format(
				wh.npu_cores || 8,
				wh.npu_mhz || 800,
				ppe.num_ppe || 2,
				wed.index != null ? wed.index : 1
			)),
		E('div', { 'class': 'an7581-hw-core-grid' }, [
			renderEngineBar('PPE0', ppe0Pct, 0, sampling),
			renderEngineBar('PPE1', ppe1Pct, 1, sampling),
			renderEngineBar('WED' + (wed.index != null ? wed.index : 1), wedPct, 2, sampling),
			renderEngineBar('98K', npu98Pct, 3, sampling)
		]),
		E('div', { 'class': 'an7581-hw-dir-row an7581-hw-mono' }, [
			E('span', { 'class': 'an7581-hw-dir-item' },
				_('%d bound / %d active').format(ppe.flows_bound || 0, ppe.flows_total || 0)),
			E('span', { 'class': 'an7581-hw-dir-item' }, [
				E('span', { 'class': 'an7581-hw-rx-label' }, '↓'),
				E('strong', {}, formatMbps(ppeRates.dn)),
				E('span', {}, '·'),
				E('span', { 'class': 'an7581-hw-tx-label' }, '↑'),
				E('strong', {}, formatMbps(ppeRates.up)),
				E('span', {}, '·'),
				E('span', { 'class': 'an7581-hw-lan-label' }, '⇄'),
				E('strong', {}, formatMbps(ppeRates.lan))
			])
		]),
		E('div', { 'class': 'an7581-hw-muted an7581-hw-mono' },
			totalBytes > 0 ? ppeFooter : _('Total ↓ 0 B · ↑ 0 B · LAN 0 B'))
	]);

	var sideStack = E('div', { 'class': 'an7581-hw-kpi-stack' }, [
		opticalCard,
		memCard
	]);

	return E('section', { 'class': 'an7581-hw-kpi-grid' }, [
		cpuCard, offloadCard, sideStack
	]);
}

function renderPortsAndEnginesSection(data, prev, dtSec) {
	var sampling = !prev || !dtSec || dtSec <= 0;
	var ports = Array.isArray(data.ports) ? data.ports : [];
	var optical = data.optical || {};
	var ppe = data.ppe || {};
	var prevPpe = prev ? (prev.ppe || null) : null;
	var wh = data.wifi_hw || {};
	var prevWh = prev ? (prev.wifi_hw || null) : null;
	var mem = data.memory || {};
	var pools = mem.pools || {};
	var temps = (data.cpu && Array.isArray(data.cpu.temps)) ? data.cpu.temps : [];
	var prevPortsMap = {};

	if (prev && Array.isArray(prev.ports)) {
		prev.ports.forEach(function(p) {
			prevPortsMap[p.name] = p;
		});
	}

	var portCards = ports.map(function(port) {
		var prevPort = prevPortsMap[port.name];
		var rxMbps = calcRateMbps(prevPort ? prevPort.rx_bytes : null, port.rx_bytes, dtSec);
		var txMbps = calcRateMbps(prevPort ? prevPort.tx_bytes : null, port.tx_bytes, dtSec);
		var isPon = port.is_pon === true;
		var isUp = isPon ? (port.carrier || optical.optical_signal || port.operstate === 'up') :
			(port.carrier || port.operstate === 'up');

		var cardCls = 'an7581-hw-port';
		var badgeText = _('Disconnected');
		var badgeCls = 'an7581-hw-badge-muted';
		var dotCls = 'an7581-hw-dot-muted';
		var linkText = port.is_en8811h ? _('EN8811H ready (2.5G)') : _('No carrier');
		var portTitle = port.name.toUpperCase() + (port.is_en8811h ? ' (2.5G)' : '');

		if (isPon) {
			cardCls += isUp ? ' an7581-hw-port-pon' : ' an7581-hw-port-down';
			badgeText = _('Optical');
			badgeCls = isUp ? 'an7581-hw-badge-primary' : 'an7581-hw-badge-muted';
			dotCls = isUp ? 'an7581-hw-dot-primary' : 'an7581-hw-dot-muted';
			linkText = formatPonMode(optical.active_mode || optical.configured_mode);
		} else if (isUp) {
			var spd = port.speed > 0 ? port.speed : 0;
			var duplexLabel = port.duplex === 'half' ? _('Half') : _('Full');

			if (spd >= 2500) {
				cardCls += ' an7581-hw-port-fast';
				badgeText = spd === 2500 ? '2.5G' : (spd + 'M');
				badgeCls = 'an7581-hw-badge-primary';
				dotCls = 'an7581-hw-dot-primary';
			} else if (spd >= 1000) {
				cardCls += ' an7581-hw-port-up';
				badgeText = spd + 'M';
				badgeCls = 'an7581-hw-badge-success';
				dotCls = 'an7581-hw-dot-success';
			} else if (spd > 0) {
				cardCls += ' an7581-hw-port-up';
				badgeText = spd + 'M';
				badgeCls = 'an7581-hw-badge-warning';
				dotCls = 'an7581-hw-dot-warning';
			} else {
				cardCls += ' an7581-hw-port-up';
				badgeText = _('Up');
				badgeCls = 'an7581-hw-badge-success';
				dotCls = 'an7581-hw-dot-success';
			}

			linkText = spd > 0 ? (spd + 'M ' + duplexLabel) : _('Link Up');
			if (port.is_en8811h)
				linkText += ' · EN8811H';
		} else {
			cardCls += ' an7581-hw-port-down';
		}

		return E('div', { 'class': cardCls }, [
			E('div', { 'class': 'an7581-hw-port-head' }, [
				E('span', { 'class': 'an7581-hw-port-name an7581-hw-mono' }, portTitle),
				E('span', { 'class': 'an7581-hw-badge ' + badgeCls }, badgeText)
			]),
			E('div', { 'class': 'an7581-hw-port-link' }, [
				E('span', { 'class': 'an7581-hw-dot ' + dotCls }),
				E('span', {}, linkText)
			]),
			E('div', { 'class': 'an7581-hw-rate-box an7581-hw-mono' }, [
				E('div', { 'class': 'an7581-hw-rate-row' }, [
					E('span', { 'class': isUp ? 'an7581-hw-rx-label' : 'an7581-hw-muted' }, '↓ ' + _('RX')),
					E('strong', {}, formatMbps(isUp ? rxMbps : 0))
				]),
				E('div', { 'class': 'an7581-hw-rate-row' }, [
					E('span', { 'class': isUp ? 'an7581-hw-tx-label' : 'an7581-hw-muted' }, '↑ ' + _('TX')),
					E('strong', {}, formatMbps(isUp ? txMbps : 0))
				])
			]),
			E('div', { 'class': 'an7581-hw-muted an7581-hw-mono' }, [
				E('div', {}, _('Total RX') + ': ' + formatBytes(port.rx_bytes)),
				E('div', {}, _('Total TX') + ': ' + formatBytes(port.tx_bytes))
			])
		]);
	});

	if (portCards.length === 0)
		portCards.push(E('div', { 'class': 'an7581-hw-muted' }, _('No physical Ethernet/PON interfaces found.')));

	/* Sub-panel 1: Dual-PPE & QDMA 16K SRAM */
	var ppeRates = calcPpeRates(prevPpe, ppe, dtSec);
	var smp = ppe.smp || {};
	var ppeBadgeCls = ppe.initialized ? 'an7581-hw-badge-success' :
		(ppe.available ? 'an7581-hw-badge-warning' : 'an7581-hw-badge-muted');
	var ppeBadgeState = ppe.initialized ? _('Accelerating') :
		(ppe.available ? _('Standby') : _('Unavailable'));

	var cpuMapStr = _('CPU%s QDMA0 · CPU%s QDMA1 · CPU%s NPU/Wi-Fi · CPU%s USB').format(
		smp.qdma0_cpu != null ? smp.qdma0_cpu : '0',
		smp.qdma1_cpu != null ? smp.qdma1_cpu : '1',
		smp.npu_cpu != null ? smp.npu_cpu : '2',
		smp.usb_cpu != null ? smp.usb_cpu : '3'
	);

	var ppeBox = E('div', { 'class': 'an7581-hw-pp-box' }, [
		E('div', { 'class': 'an7581-hw-pp-head' }, [
			E('span', { 'class': 'an7581-hw-pp-title' },
				_('Dual-PPE Hardware Flow Table & QDMA 16K SRAM Engine')),
			E('div', { 'class': 'an7581-hw-pp-badges' }, [
				E('span', { 'class': 'an7581-hw-badge ' + ppeBadgeCls },
					_('Dual-PPE') + ': ' + ppeBadgeState),
				E('span', { 'class': 'an7581-hw-badge an7581-hw-badge-primary' },
					_('Fast bind: L2B=%d / L3=%d pkts').format(
						ppe.bind_rate_l2b || 0, ppe.bind_rate_l3 || 0)),
				E('span', { 'class': 'an7581-hw-badge an7581-hw-badge-muted' },
					_('SRAM Table: %d entries (%d× 8K)').format(
						ppe.sram_max || 16384, ppe.num_ppe || 2))
			])
		]),
		E('div', { 'class': 'an7581-hw-pp-grid' }, [
			E('div', { 'class': 'an7581-hw-pp-card' }, [
				E('div', { 'class': 'an7581-hw-muted' }, _('PPE FOE Hardware Flow Table')),
				E('div', { 'class': 'an7581-hw-pp-val an7581-hw-mono' },
					_('%d bound / %d active entries').format(
						ppe.flows_bound || 0, ppe.flows_total || 0)),
				E('div', { 'class': 'an7581-hw-muted an7581-hw-mono' },
					_('IPv4 %d · IPv6 %d · TCP %d · UDP %d · SW %d').format(
						ppe.bound_ipv4 || 0,
						ppe.bound_ipv6 || 0,
						ppe.bound_tcp || 0,
						ppe.bound_udp || 0,
						ppe.flows_sw_offload || 0
					))
			]),
			E('div', { 'class': 'an7581-hw-pp-card' }, [
				E('div', { 'class': 'an7581-hw-muted' }, _('Hardware Forwarding Throughput (WAN & LAN/Wi-Fi)')),
				E('div', { 'class': 'an7581-hw-dir-row an7581-hw-mono' }, [
					E('span', { 'class': 'an7581-hw-dir-item' }, [
						E('span', { 'class': 'an7581-hw-rx-label' }, '↓ ' + _('WAN DN')),
						E('strong', {}, formatMbps(ppeRates.dn))
					]),
					E('span', { 'class': 'an7581-hw-muted' },
						formatCount(ppe.wan_rx_pkts || 0) + ' ' + _('pkts'))
				]),
				E('div', { 'class': 'an7581-hw-dir-row an7581-hw-mono' }, [
					E('span', { 'class': 'an7581-hw-dir-item' }, [
						E('span', { 'class': 'an7581-hw-tx-label' }, '↑ ' + _('WAN UP')),
						E('strong', {}, formatMbps(ppeRates.up))
					]),
					E('span', { 'class': 'an7581-hw-muted' },
						formatCount(ppe.wan_tx_pkts || 0) + ' ' + _('pkts'))
				]),
				E('div', { 'class': 'an7581-hw-dir-row an7581-hw-mono' }, [
					E('span', { 'class': 'an7581-hw-dir-item' }, [
						E('span', { 'class': 'an7581-hw-lan-label' }, '⇄ ' + _('LAN/Wi-Fi')),
						E('strong', {}, formatMbps(ppeRates.lan))
					]),
					E('span', { 'class': 'an7581-hw-muted' },
						formatCount(Math.max(ppe.lan_rx_pkts || 0, ppe.lan_tx_pkts || 0)) + ' ' + _('pkts'))
				]),
				E('div', { 'class': 'an7581-hw-muted an7581-hw-mono' },
					_('Slow-path CPU bridge pkts: %s').format(formatCount(ppe.sw_pkts || 0)))
			]),
			E('div', { 'class': 'an7581-hw-pp-card' }, [
				E('div', { 'class': 'an7581-hw-muted' }, _('QDMA Buffer Pool & Quad-Core SMP Isolation')),
				E('div', { 'class': 'an7581-hw-pp-val an7581-hw-mono' },
					_('QDMA0 %d MiB · QDMA1 %d MiB').format(
						pools.qdma0_mb || 32, pools.qdma1_mb || 16)),
				E('div', { 'class': 'an7581-hw-muted an7581-hw-mono' }, cpuMapStr),
				E('div', { 'class': 'an7581-hw-muted an7581-hw-mono' },
					_('RPS: %s · NPU WDT: %d').format(
						smp.rps_disabled !== false ? _('Off') : _('On'),
						smp.npu_wdt_count || 0
					))
			])
		])
	]);

	/* Sub-panel 2: MT7916 Wi-Fi Hardware Offload (WED1 TX + 98K NPU Direct RX) */
	var wed = wh.wed || {};
	var prevWed = prevWh ? (prevWh.wed || {}) : {};
	var npuRx = wh.npu_rx || {};
	var prevNpuRx = prevWh ? (prevWh.npu_rx || {}) : {};
	var wedRings = Array.isArray(wed.rings) ? wed.rings : [];
	var prevWedRings = Array.isArray(prevWed.rings) ? prevWed.rings : [];
	var ringMap = {};
	var prevRingMap = {};

	wedRings.forEach(function(r) { if (r) ringMap[r.id] = r; });
	prevWedRings.forEach(function(r) { if (r) prevRingMap[r.id] = r; });

	var wed0Pps = calcRingDelta(prevRingMap[0], ringMap[0], dtSec);
	var wed1Pps = calcRingDelta(prevRingMap[1], ringMap[1], dtSec);
	var tx0MsduPps = calcDeltaRate(prevWh ? prevWh.band0_tx_msdu : null, wh.band0_tx_msdu, dtSec);
	var tx1MsduPps = calcDeltaRate(prevWh ? prevWh.band1_tx_msdu : null, wh.band1_tx_msdu, dtSec);
	var rx0SlowPps = calcDeltaRate(
		prevNpuRx.band0 ? prevNpuRx.band0.packets : null,
		npuRx.band0 ? npuRx.band0.packets : 0,
		dtSec
	);
	var rx1SlowPps = calcDeltaRate(
		prevNpuRx.band1 ? prevNpuRx.band1.packets : null,
		npuRx.band1 ? npuRx.band1.packets : 0,
		dtSec
	);

	var wifiEngineItems = [
		{
			label: 'WED Ring0 (2.4G TX)',
			pps: Math.max(wed0Pps, tx0MsduPps),
			cap: 45000,
			footer: _('%s · TX %s').format(formatPps(tx0MsduPps), formatCount(wh.band0_tx_msdu || 0))
		},
		{
			label: 'WED Ring1 (5G TX)',
			pps: Math.max(wed1Pps, tx1MsduPps),
			cap: 150000,
			footer: _('%s · TX %s').format(formatPps(tx1MsduPps), formatCount(wh.band1_tx_msdu || 0))
		},
		{
			label: '98K Ch0 (2.4G RX)',
			pps: rx0SlowPps,
			cap: 15000,
			footer: _('%s · Learn %s').format(
				formatPps(rx0SlowPps),
				formatCount(npuRx.band0 ? npuRx.band0.packets : 0)
			)
		},
		{
			label: '98K Ch1 (5G RX)',
			pps: rx1SlowPps,
			cap: 15000,
			footer: _('%s · Learn %s').format(
				formatPps(rx1SlowPps),
				formatCount(npuRx.band1 ? npuRx.band1.packets : 0)
			)
		}
	];

	var wifiCoreCards = wifiEngineItems.map(function(item, idx) {
		var pct = calcPercent(item.pps, item.cap, 50);
		var barWidth = sampling ? 0 : pct;

		return E('div', { 'class': 'an7581-hw-npu-core' }, [
			E('div', { 'class': 'an7581-hw-npu-core-top an7581-hw-mono' }, [
				E('span', {}, item.label),
				E('strong', {}, sampling ? '--' : (pct + '%'))
			]),
			E('div', { 'class': 'an7581-hw-track' }, [
				E('div', {
					'class': 'an7581-hw-fill ' + barFillClass(barWidth, idx),
					'style': 'width:' + barWidth + '%'
				})
			]),
			E('div', { 'class': 'an7581-hw-muted an7581-hw-mono' }, item.footer)
		]);
	});

	var ring0 = ringMap[0];
	var ring1 = ringMap[1];
	var ringIdxStr = 'Ring0 ' + (ring0 ? (ring0.cpu_idx + '/' + ring0.dma_idx) : '--') +
		' · Ring1 ' + (ring1 ? (ring1.cpu_idx + '/' + ring1.dma_idx) : '--');
	var npuErrCount = (npuRx.band0 ? (npuRx.band0.errors || 0) : 0) +
		(npuRx.band1 ? (npuRx.band1.errors || 0) : 0);

	var wifiTempParts = [];

	temps.forEach(function(t) {
		if (t && t.kind === 'wifi' && t.temp_c != null)
			wifiTempParts.push(t.label + ' ' + Number(t.temp_c).toFixed(1) + '°C');
	});

	var wedBadgeCls = wed.active ? 'an7581-hw-badge-success' : 'an7581-hw-badge-muted';
	var wedBadgeText = wed.active ? _('Active') : _('Unavailable');
	var npuBadgeCls = (npuRx.started && npuRx.direct) ? 'an7581-hw-badge-success' :
		(npuRx.started ? 'an7581-hw-badge-warning' : 'an7581-hw-badge-muted');
	var npuBadgeText = (npuRx.started && npuRx.direct) ? _('Direct Active') :
		(npuRx.started ? _('Started') : _('Unavailable'));

	var wifiBox = E('div', { 'class': 'an7581-hw-pp-box' }, [
		E('div', { 'class': 'an7581-hw-pp-head' }, [
			E('span', { 'class': 'an7581-hw-pp-title' },
				_('MT7916 Wi-Fi Hardware Offload (WED1 TX + 98K NPU Direct RX)')),
			E('div', { 'class': 'an7581-hw-pp-badges' }, [
				E('span', { 'class': 'an7581-hw-badge ' + wedBadgeCls },
					_('WED%d Downlink (TX)').format(wed.index != null ? wed.index : 1) + ': ' + wedBadgeText),
				E('span', { 'class': 'an7581-hw-badge ' + npuBadgeCls },
					_('98K NPU Uplink (RX)') + ': ' + npuBadgeText)
			])
		]),
		E('div', { 'class': 'an7581-hw-npu-box' }, [
			E('div', { 'class': 'an7581-hw-npu-head' }, [
				E('span', { 'class': 'an7581-hw-pp-title' },
					_('Wi-Fi Offload Engines (%d× RV32 @ %dMHz + WED%d v1)').format(
						wh.npu_cores || 8,
						wh.npu_mhz || 800,
						wed.index != null ? wed.index : 1
					)),
				E('span', { 'class': 'an7581-hw-muted an7581-hw-mono' },
					_('HW TX %s · Slow-path RX %s').format(
						formatPps(tx0MsduPps + tx1MsduPps),
						formatPps(rx0SlowPps + rx1SlowPps)
					))
			]),
			E('div', { 'class': 'an7581-hw-npu-grid' }, wifiCoreCards)
		]),
		E('div', { 'class': 'an7581-hw-pp-grid' }, [
			E('div', { 'class': 'an7581-hw-pp-card' }, [
				E('div', { 'class': 'an7581-hw-muted' }, _('WED1 Downlink TX (PSE → WDMA1 → WED1 → MT7916)')),
				E('div', { 'class': 'an7581-hw-pp-val an7581-hw-mono' },
					_('2.4G %s · 5G %s MSDU').format(
						formatCount(wh.band0_tx_msdu || 0),
						formatCount(wh.band1_tx_msdu || 0)
					)),
				E('div', { 'class': 'an7581-hw-muted an7581-hw-mono' },
					_('Token pool 4096 · BA miss %s/%s').format(
						formatCount(wh.band0_ba_miss || 0),
						formatCount(wh.band1_ba_miss || 0)
					)),
				E('div', { 'class': 'an7581-hw-muted an7581-hw-mono' }, ringIdxStr)
			]),
			E('div', { 'class': 'an7581-hw-pp-card' }, [
				E('div', { 'class': 'an7581-hw-muted' }, _('98K NPU Direct RX (MT7916 → 98K RV32 → TDMA → PPE0)')),
				E('div', { 'class': 'an7581-hw-pp-val an7581-hw-mono' },
					_('%d× RV32 @ %dMHz · PPE learn %s').format(
						wh.npu_cores || 8,
						wh.npu_mhz || 800,
						formatCount(npuRx.ppe_learn || 0)
					)),
				E('div', { 'class': 'an7581-hw-muted an7581-hw-mono' },
					_('First-pkt 2.4G %s · 5G %s').format(
						formatCount(npuRx.band0 ? npuRx.band0.packets : 0),
						formatCount(npuRx.band1 ? npuRx.band1.packets : 0)
					)),
				E('div', { 'class': 'an7581-hw-muted an7581-hw-mono' },
					_('Invalid/Alloc errors: %d · Model %d Port %d').format(
						npuErrCount,
						npuRx.model || 2,
						npuRx.port || 3
					))
			]),
			E('div', { 'class': 'an7581-hw-pp-card' }, [
				E('div', { 'class': 'an7581-hw-muted' }, _('NPU Reserved Memory & Radio Temps')),
				E('div', { 'class': 'an7581-hw-pp-val an7581-hw-mono' },
					_('PKT %d MiB · RV32 %d MiB · BA %d MiB').format(
						pools.npu_pkt_mb || 16,
						pools.npu_bin_mb || 10,
						pools.npu_ba_mb || 2
					)),
				E('div', { 'class': 'an7581-hw-muted an7581-hw-mono' },
					wifiTempParts.length > 0 ?
						(_('Radio temp') + ': ' + wifiTempParts.join(' · ')) :
						(_('Radio temp') + ': --')),
				E('div', { 'class': 'an7581-hw-muted an7581-hw-mono' },
					_('TDMA HW Enqueue Lock: %s').format(_('Enabled')))
			])
		])
	]);

	return E('section', { 'class': 'an7581-hw-panel' }, [
		E('div', { 'class': 'an7581-hw-panel-head' }, [
			E('h3', {}, _('Physical Network Interfaces & AN7581 Hardware Acceleration')),
			E('span', { 'class': 'an7581-hw-muted an7581-hw-mono' },
				'AN7581 (2× PPE + QDMA 16K + EN8811H 2.5G + 3× GEPHY + WED1 + 98K NPU)')
		]),
		E('div', { 'class': 'an7581-hw-panel-body' }, [
			E('div', { 'class': 'an7581-hw-ports-grid' }, portCards),
			ppeBox,
			wifiBox
		])
	]);
}

return view.extend({
	load: function() {
		return callHwStatus();
	},

	render: function(initialData) {
		var self = this;

		if (!document.getElementById('an7581-hw-css')) {
			var cssHref = L.resource('view/an7581-hw/status.css');
			var link = document.createElement('link');
			link.id = 'an7581-hw-css';
			link.rel = 'stylesheet';
			link.href = cssHref + (cssHref.indexOf('?') >= 0 ? '&' : '?') + 'v=1';
			document.head.appendChild(link);
		}

		this.prevData = null;
		this.currData = initialData || {};
		this.polling = true;

		var contentBox = E('div', { 'id': 'an7581-hw-content' });
		var pollDot = E('span', { 'class': 'an7581-hw-dot an7581-hw-dot-success' });
		var pollLabel = E('span', {}, _('Auto refresh: On (3s)'));

		var updateView = function(nextData) {
			var prev = self.currData;
			var dtSec = 0;

			if (prev && prev.uptime != null && nextData && nextData.uptime != null)
				dtSec = nextData.uptime - prev.uptime;

			self.prevData = prev;
			self.currData = nextData || {};

			dom.content(contentBox, [
				renderKpiSection(self.currData, self.prevData, dtSec),
				renderPortsAndEnginesSection(self.currData, self.prevData, dtSec)
			]);
		};

		var doRefresh = function() {
			return callHwStatus().then(function(nextData) {
				updateView(nextData);
			});
		};

		var pollBtn = E('button', {
			'type': 'button',
			'class': 'an7581-hw-btn',
			'click': function() {
				self.polling = !self.polling;
				pollDot.className = 'an7581-hw-dot ' +
					(self.polling ? 'an7581-hw-dot-success' : 'an7581-hw-dot-muted');
				dom.content(pollLabel, self.polling ?
					_('Auto refresh: On (3s)') : _('Auto refresh: Paused'));
			}
		}, [ pollDot, pollLabel ]);

		var refreshBtn = E('button', {
			'type': 'button',
			'class': 'an7581-hw-btn an7581-hw-btn-primary',
			'click': function() {
				doRefresh();
			}
		}, _('Refresh now'));

		var boardModel = (this.currData.cpu && this.currData.cpu.model) ?
			this.currData.cpu.model : 'ZNXT ZN515XG-D';

		dom.content(contentBox, [
			renderKpiSection(this.currData, null, 0),
			renderPortsAndEnginesSection(this.currData, null, 0)
		]);

		window.setTimeout(function() {
			if (self.polling)
				doRefresh();
		}, 900);

		poll.add(function() {
			if (!self.polling)
				return Promise.resolve();
			return doRefresh();
		}, 3);

		return E('div', { 'class': 'an7581-hw-root' }, [
			E('div', { 'class': 'an7581-hw-header' }, [
				E('div', { 'class': 'an7581-hw-title-wrap' }, [
					E('div', { 'class': 'an7581-hw-logo' }, 'AN'),
					E('div', {}, [
						E('h2', {}, _('AN7581 Hardware Status')),
						E('div', { 'class': 'an7581-hw-subtitle' }, boardModel)
					])
				]),
				E('div', { 'class': 'an7581-hw-controls' }, [ pollBtn, refreshBtn ])
			]),
			contentBox
		]);
	},

	handleSaveApply: null,
	handleSave: null,
	handleReset: null
});
