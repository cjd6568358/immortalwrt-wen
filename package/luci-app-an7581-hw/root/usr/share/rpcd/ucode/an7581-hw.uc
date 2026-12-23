#!/usr/bin/env ucode
// SPDX-License-Identifier: Apache-2.0

'use strict';

import { access, lsdir, popen, readfile } from 'fs';

function read_text(path) {
	let data = readfile(path);

	if (data == null)
		return null;

	return trim(join('', split(data, '\x00')));
}

function read_num(path) {
	let text = read_text(path);

	if (text == null || text == '')
		return null;

	let m = match(text, /^-?\d+$/);

	if (!m)
		return null;

	return +text;
}

function read_first_text(paths) {
	for (let p in paths) {
		let text = readfile(p);

		if (text != null && text != '')
			return text;
	}

	return null;
}

function read_uptime() {
	let text = read_text('/proc/uptime');

	if (!text)
		return null;

	let parts = split(text, /\s+/);

	return length(parts) > 0 ? +parts[0] : null;
}

function read_temps() {
	let temps = [];
	let thermal_entries = lsdir('/sys/class/thermal') || [];

	sort(thermal_entries);

	for (let entry in thermal_entries) {
		if (!match(entry, /^thermal_zone\d+$/))
			continue;

		let base = '/sys/class/thermal/' + entry;
		let raw = read_num(base + '/temp');

		if (raw == null || raw <= -273000)
			continue;

		let ztype = read_text(base + '/type') || entry;
		let label = ztype;
		let kind = 'thermal';

		if (ztype == 'cpu-thermal') {
			label = 'CPU';
			kind = 'cpu';
		} else if (ztype == 'cpu-die-thermal') {
			label = 'Die';
			kind = 'die';
		} else if (match(ztype, /^(cpu|soc|pvt)/i)) {
			label = 'CPU';
			kind = 'cpu';
		}

		push(temps, {
			label: label,
			temp_c: raw / 1000.0,
			kind: kind
		});
	}

	let ieee_entries = lsdir('/sys/class/ieee80211') || [];

	sort(ieee_entries);

	for (let phy in ieee_entries) {
		if (!match(phy, /^phy\d+$/))
			continue;

		let dirs = [
			'/sys/class/ieee80211/' + phy,
			'/sys/class/ieee80211/' + phy + '/hwmon',
			'/sys/class/ieee80211/' + phy + '/device/hwmon'
		];

		for (let hroot in dirs) {
			if (!access(hroot, 'r'))
				continue;

			let hmons = lsdir(hroot) || [];
			let found = false;

			sort(hmons);

			for (let hm in hmons) {
				if (!match(hm, /^hwmon\d+$/))
					continue;

				let raw = read_num(hroot + '/' + hm + '/temp1_input');

				if (raw == null || raw <= -273000)
					continue;

				let wlabel = (phy == 'phy0') ? '2.4G' :
					((phy == 'phy1') ? '5G' : ('Wi-Fi ' + phy));

				push(temps, {
					label: wlabel,
					phy: phy,
					temp_c: raw / 1000.0,
					kind: 'wifi'
				});
				found = true;
				break;
			}

			if (found)
				break;
		}
	}

	return temps;
}

function read_cpu() {
	let model = read_text('/proc/device-tree/model') ||
		read_text('/tmp/sysinfo/model') ||
		'ZNXT ZN515XG-D';
	let compat = read_text('/proc/device-tree/compatible') || '';
	let soc = (index(compat, '7583') >= 0) ? 'AN7583' : 'AN7581';

	let cpu_mhz = 1200;
	let cur_khz = read_num('/sys/devices/system/cpu/cpu0/cpufreq/scaling_cur_freq');

	if (cur_khz != null && cur_khz > 0) {
		cpu_mhz = int(cur_khz / 1000.0 + 0.5);
	} else {
		let clk_hz = read_num('/sys/kernel/debug/clk/cpu/clk_rate');

		if (clk_hz != null && clk_hz > 0)
			cpu_mhz = int(clk_hz / 1000000.0 + 0.5);
	}

	let max_mhz = cpu_mhz;
	let max_khz = read_num('/sys/devices/system/cpu/cpu0/cpufreq/cpuinfo_max_freq');

	if (max_khz != null && max_khz > 0)
		max_mhz = int(max_khz / 1000.0 + 0.5);

	let governor = read_text('/sys/devices/system/cpu/cpu0/cpufreq/scaling_governor') || '';
	let load = [ 0, 0, 0 ];
	let load_text = read_text('/proc/loadavg');

	if (load_text) {
		let lp = split(load_text, /\s+/);

		if (length(lp) >= 3)
			load = [ +lp[0], +lp[1], +lp[2] ];
	}

	let total = null;
	let cores = [];
	let stat_text = readfile('/proc/stat');

	if (stat_text) {
		for (let line in split(stat_text, '\n')) {
			let m = match(line, /^(cpu(\d*))\s+(.+)$/);

			if (!m)
				continue;

			let cols = split(trim(m[3]), /\s+/);

			if (length(cols) < 4)
				continue;

			let user = +cols[0];
			let nice = +cols[1];
			let sys = +cols[2];
			let idle = +cols[3];
			let iowait = length(cols) > 4 ? +cols[4] : 0;
			let irq = length(cols) > 5 ? +cols[5] : 0;
			let softirq = length(cols) > 6 ? +cols[6] : 0;
			let steal = length(cols) > 7 ? +cols[7] : 0;
			let all = user + nice + sys + idle + iowait + irq + softirq + steal;
			let idle_all = idle + iowait;

			if (m[2] == '') {
				total = { total: all, idle: idle_all };
			} else {
				push(cores, {
					id: +m[2],
					total: all,
					idle: idle_all
				});
			}
		}
	}

	let temps = read_temps();
	let cpu_temp_c = null;

	for (let t in temps) {
		if (t.kind == 'cpu' && t.temp_c != null) {
			cpu_temp_c = t.temp_c;
			break;
		}
	}

	return {
		model: model,
		soc: soc,
		cpu_mhz: cpu_mhz,
		max_mhz: max_mhz,
		governor: governor,
		load: load,
		total: total,
		cores: cores,
		temp_c: cpu_temp_c,
		temps: temps
	};
}

function read_dt_reg_size_mb(path) {
	let r = readfile(path);

	if (r == null || length(r) < 16)
		return 0;

	let sz = (ord(r, 12) << 24) | (ord(r, 13) << 16) | (ord(r, 14) << 8) | ord(r, 15);

	if (sz < 0)
		return 0;

	return int(sz / (1024 * 1024) + 0.5);
}

function read_memory() {
	let mem_text = readfile('/proc/meminfo');
	let pools = {
		qdma0_mb: 0,
		qdma1_mb: 0,
		npu_pkt_mb: 0,
		npu_bin_mb: 0,
		npu_ba_mb: 0
	};
	let info = {
		total_kb: 0,
		available_kb: 0,
		free_kb: 0,
		buffers_kb: 0,
		cached_kb: 0,
		ddr_mb: 0,
		reserved_mb: 0,
		pools: pools
	};

	if (mem_text) {
		for (let line in split(mem_text, '\n')) {
			let m = match(line, /^([A-Za-z0-9_()]+):\s+(\d+)/);

			if (!m)
				continue;

			let key = m[1];
			let val = +m[2];

			if (key == 'MemTotal')
				info.total_kb = val;
			else if (key == 'MemAvailable')
				info.available_kb = val;
			else if (key == 'MemFree')
				info.free_kb = val;
			else if (key == 'Buffers')
				info.buffers_kb = val;
			else if (key == 'Cached')
				info.cached_kb = val;
		}
	}

	if (info.available_kb == 0 && info.free_kb > 0)
		info.available_kb = info.free_kb + info.buffers_kb + info.cached_kb;

	let total_mb = info.total_kb / 1024.0;
	let ddr_mb = 128;

	while (ddr_mb < total_mb && ddr_mb < 16384)
		ddr_mb *= 2;

	info.ddr_mb = ddr_mb;
	info.reserved_mb = ddr_mb > total_mb ? int(ddr_mb - total_mb + 0.5) : 0;

	let rm_root = '/sys/firmware/devicetree/base/reserved-memory';
	let rm_entries = lsdir(rm_root) || [];

	for (let entry in rm_entries) {
		let reg_path = rm_root + '/' + entry + '/reg';

		if (match(entry, /^qdma0-buf/))
			pools.qdma0_mb = read_dt_reg_size_mb(reg_path);
		else if (match(entry, /^qdma1-buf/))
			pools.qdma1_mb = read_dt_reg_size_mb(reg_path);
		else if (match(entry, /^npu-pkt/))
			pools.npu_pkt_mb = read_dt_reg_size_mb(reg_path);
		else if (match(entry, /^npu-binary/))
			pools.npu_bin_mb = read_dt_reg_size_mb(reg_path);
		else if (match(entry, /^npu-ba/))
			pools.npu_ba_mb = read_dt_reg_size_mb(reg_path);
	}

	return info;
}

function read_ponctl_fallback(optical) {
	if (!access('/usr/sbin/ponctl', 'x'))
		return;

	let proc = popen('/usr/sbin/ponctl --device pon0 status --json 2>/dev/null', 'r');

	if (!proc)
		return;

	let out = proc.read('all');

	proc.close();

	if (!out)
		return;

	try {
		let snap = json(trim(out));

		if (!snap || !snap.line)
			return;

		optical.available = true;
		optical.configured_mode = snap.line.configured_mode || '';
		optical.active_mode = snap.line.active_mode || '';
		optical.lifecycle = snap.line.lifecycle || '';
		optical.optical_signal = snap.line.optical_signal === true;
		optical.xgtc_sync = (snap.line.xgtc_sync != null &&
			snap.line.xgtc_sync != '' &&
			snap.line.xgtc_sync != 'hunt' &&
			snap.line.xgtc_sync != '0');

		if (snap.registration) {
			if (snap.registration.onu_state)
				optical.onu_state_name = snap.registration.onu_state;
			optical.onu_id_valid = snap.registration.onu_id_valid === true;
			optical.serial_configured = snap.registration.serial_configured === true;
			optical.upstream_tx_armed = snap.registration.upstream_tx_armed === true;
		}
		if (snap.datapath)
			optical.service_ready = snap.datapath.service_ready === true;

		if (snap.frontend && !snap.frontend.error) {
			optical.diag_ok = true;
			if (snap.frontend.calibration)
				optical.calibration = snap.frontend.calibration;
			if (snap.frontend.rx_power_dbm != null) {
				let rxd = +snap.frontend.rx_power_dbm;

				optical.rx_dbm = (!optical.optical_signal && rxd <= -39.5) ? null : rxd;
			}
			if (snap.frontend.tx_power_dbm != null) {
				let txd = +snap.frontend.tx_power_dbm;

				optical.tx_dbm = (!optical.upstream_tx_armed && txd <= -39.5) ? null : txd;
			}
			if (snap.frontend.temperature_celsius != null)
				optical.temp_c = +snap.frontend.temperature_celsius;
			if (snap.frontend.voltage_volts != null)
				optical.voltage_v = +snap.frontend.voltage_volts;
			if (snap.frontend.tx_bias_ma != null)
				optical.tx_bias_ma = +snap.frontend.tx_bias_ma;
		}
	} catch (e) {
	}
}

function read_optical() {
	let optical = {
		available: false,
		configured_mode: '',
		active_mode: '',
		lifecycle: '',
		optical_signal: false,
		xgtc_sync: false,
		eo_fom: 0,
		onu_state_name: '',
		onu_id_valid: false,
		onu_id: 1023,
		serial_configured: false,
		upstream_tx_armed: false,
		service_ready: false,
		ploamd_accepted: 0,
		ploamd_rejected: 0,
		calibration: '',
		diag_ok: false,
		temp_raw: null,
		voltage_raw: null,
		tx_bias_raw: null,
		tx_pwr_raw: null,
		rx_pwr_raw: null,
		rx_dbm: null,
		tx_dbm: null,
		temp_c: null,
		voltage_v: null,
		tx_bias_ma: null,
		tx_pkts: 0,
		rx_pkts: 0,
		tx_drop: 0,
		rx_crc_err: 0,
		bosa_vendor_pn: 'EN7572'
	};

	let base = '/sys/kernel/debug/airoha-xpon-pon0';
	let line_txt = readfile(base + '/line');

	if (!line_txt) {
		read_ponctl_fallback(optical);
		return optical;
	}

	optical.available = true;

	for (let line in split(line_txt, '\n')) {
		let m;

		if ((m = match(line, /^configured_mode:\s*(\S+)/)))
			optical.configured_mode = m[1];
		else if ((m = match(line, /^active_mode:\s*(\S+)/)))
			optical.active_mode = m[1];
		else if ((m = match(line, /^lifecycle:\s*(\S+)/)))
			optical.lifecycle = m[1];
		else if ((m = match(line, /^optical_signal:\s*(\d+)/)))
			optical.optical_signal = (+m[1]) != 0;
		else if ((m = match(line, /^upstream_tx_armed:\s*(\d+)/)))
			optical.upstream_tx_armed = (+m[1]) != 0;
		else if ((m = match(line, /^service_ready:\s*(\d+)/)))
			optical.service_ready = (+m[1]) != 0;
	}

	let reg_txt = readfile(base + '/registration');

	if (reg_txt) {
		for (let line in split(reg_txt, '\n')) {
			let m;

			if ((m = match(line, /^onu_state:\s*(\S+)/))) {
				optical.onu_state_name = m[1];
			} else if ((m = match(line, /^onu_id:\s*(\d+)/))) {
				optical.onu_id = +m[1];
				optical.onu_id_valid = optical.onu_id < 1023;
			} else if ((m = match(line, /^serial_configured:\s*(\d+)/))) {
				optical.serial_configured = (+m[1]) != 0;
			} else if ((m = match(line, /^ploamd_accepted:\s*(\d+)/))) {
				optical.ploamd_accepted = +m[1];
			} else if ((m = match(line, /^ploamd_rejected:\s*(\d+)/))) {
				optical.ploamd_rejected = +m[1];
			}
		}
	}

	let pcs_txt = readfile(base + '/pcs');

	if (pcs_txt) {
		for (let line in split(pcs_txt, '\n')) {
			let m;

			if ((m = match(line, /^xgtc_sync:\s*(\S+)/)))
				optical.xgtc_sync = (m[1] != 'hunt' && m[1] != '0');
			else if ((m = match(line, /^eo_fom:\s*(\d+)/)))
				optical.eo_fom = +m[1];
		}
	}

	let dp_txt = readfile(base + '/datapath');

	if (dp_txt) {
		for (let line in split(dp_txt, '\n')) {
			let m;

			if ((m = match(line, /^tx_packets_completed:\s*(\d+)/)))
				optical.tx_pkts = +m[1];
			else if ((m = match(line, /^rx_packets_delivered:\s*(\d+)/)))
				optical.rx_pkts = +m[1];
			else if ((m = match(line, /^tx_packets_dropped:\s*(\d+)/)))
				optical.tx_drop = +m[1];
			else if ((m = match(line, /^rx_crc_errors:\s*(\d+)/)))
				optical.rx_crc_err = +m[1];
		}
	}

	let fe_txt = readfile(base + '/frontend');

	if (fe_txt) {
		let fe_err = 1;
		let calib = '';

		for (let line in split(fe_txt, '\n')) {
			let m;

			if ((m = match(line, /^error:\s*(-?\d+)/))) {
				fe_err = +m[1];
			} else if ((m = match(line, /^calibration:\s*(\S+)/))) {
				calib = m[1];
				optical.calibration = calib;
			} else if ((m = match(line, /^temperature_8472:\s*(0x[0-9a-fA-F]+|\d+)/))) {
				let raw = +m[1];

				optical.temp_raw = raw;
				optical.temp_c = ((raw >= 0x8000) ? (raw - 0x10000) : raw) / 256.0;
			} else if ((m = match(line, /^voltage_8472:\s*(0x[0-9a-fA-F]+|\d+)/))) {
				let raw = +m[1];

				optical.voltage_raw = raw;
				optical.voltage_v = raw / 10000.0;
			} else if ((m = match(line, /^tx_bias_8472:\s*(0x[0-9a-fA-F]+|\d+)/))) {
				let raw = +m[1];

				optical.tx_bias_raw = raw;
				optical.tx_bias_ma = raw * 0.002;
			} else if ((m = match(line, /^tx_power_8472:\s*(0x[0-9a-fA-F]+|\d+)/))) {
				optical.tx_pwr_raw = +m[1];
			} else if ((m = match(line, /^rx_power_8472:\s*(0x[0-9a-fA-F]+|\d+)/))) {
				optical.rx_pwr_raw = +m[1];
			}
		}

		optical.diag_ok = (fe_err == 0 && calib == 'ready');

		if (!optical.optical_signal && optical.rx_pwr_raw != null && optical.rx_pwr_raw <= 2)
			optical.rx_pwr_raw = null;
		if (!optical.upstream_tx_armed && optical.tx_pwr_raw != null && optical.tx_pwr_raw <= 2)
			optical.tx_pwr_raw = null;
	}

	return optical;
}

function read_smp_and_irqs() {
	let smp = {
		qdma0_cpu: null,
		qdma1_cpu: null,
		npu_cpu: null,
		wifi_cpu: null,
		usb_cpu: null,
		rps_disabled: true,
		npu_wdt_count: 0
	};

	let rps = read_text('/sys/class/net/eth0/queues/rx-0/rps_cpus');

	if (rps != null && rps != '' && rps != '0')
		smp.rps_disabled = false;

	let irq_text = readfile('/proc/interrupts');

	if (!irq_text)
		return smp;

	for (let line in split(irq_text, '\n')) {
		let m = match(line, /^\s*(\d+):\s+(\d+)\s+(\d+)\s+(\d+)\s+(\d+)\s+(.+)$/);

		if (!m)
			continue;

		let irq_id = m[1];
		let rest = m[6];
		let sum = (+m[2]) + (+m[3]) + (+m[4]) + (+m[5]);

		if (index(rest, 'airoha-npu-wdt') >= 0) {
			smp.npu_wdt_count += sum;
			continue;
		}

		let aff = read_text('/proc/irq/' + irq_id + '/smp_affinity_list');

		if (smp.qdma0_cpu == null && match(rest, /\bairoha_eth\.0\s*$/))
			smp.qdma0_cpu = aff;
		else if (smp.qdma1_cpu == null && match(rest, /\bairoha_eth\.4\s*$/))
			smp.qdma1_cpu = aff;
		else if (smp.npu_cpu == null && index(rest, 'mt7915-npu-rx') >= 0)
			smp.npu_cpu = aff;
		else if (smp.wifi_cpu == null && match(rest, /\bmt7915e\s*$/))
			smp.wifi_cpu = aff;
		else if (smp.usb_cpu == null && index(rest, 'xhci-hcd:usb1') >= 0)
			smp.usb_cpu = aff;
	}

	return smp;
}

let flow_cache = {
	ts: -100,
	flows_total: 0,
	flows_bound: 0,
	flows_sw_offload: 0,
	bound_ipv4: 0,
	bound_ipv6: 0,
	bound_tcp: 0,
	bound_udp: 0
};

function read_flow_stats(now_uptime) {
	let live_total = read_num('/proc/sys/net/netfilter/nf_conntrack_count');

	if (live_total != null)
		flow_cache.flows_total = live_total;

	let need_refresh = (flow_cache.ts < 0 ||
		now_uptime == null ||
		(now_uptime - flow_cache.ts) < 0 ||
		(now_uptime - flow_cache.ts) >= 6.0);

	if (!need_refresh)
		return flow_cache;

	let ct = readfile('/proc/net/nf_conntrack');

	if (ct == null)
		return flow_cache;

	let hw_parts = split(ct, '[HW_OFFLOAD]');
	let hw = length(hw_parts) - 1;
	let v4 = 0;
	let v6 = 0;
	let tcp = 0;
	let udp = 0;

	for (let i = 0; i < hw; i++) {
		let chunk = hw_parts[i];
		let nl = rindex(chunk, '\n');
		let head = (nl >= 0) ? substr(chunk, nl + 1, 28) : substr(chunk, 0, 28);

		if (substr(head, 0, 4) == 'ipv6')
			v6++;
		else
			v4++;

		if (index(head, 'tcp') >= 0)
			tcp++;
		else if (index(head, 'udp') >= 0)
			udp++;
	}

	let sw = length(split(ct, ' [OFFLOAD] ')) - 1;

	flow_cache.ts = (now_uptime != null) ? now_uptime : 0;
	flow_cache.flows_bound = hw;
	flow_cache.flows_sw_offload = sw;
	flow_cache.bound_ipv4 = v4;
	flow_cache.bound_ipv6 = v6;
	flow_cache.bound_tcp = tcp;
	flow_cache.bound_udp = udp;

	return flow_cache;
}

function read_ppe(ports, uptime_sec) {
	let ppe = {
		available: false,
		initialized: false,
		num_ppe: 2,
		sram_max: 16384,
		bind_rate_l2b: 0,
		bind_rate_l3: 0,
		flows_total: 0,
		flows_bound: 0,
		flows_sw_offload: 0,
		bound_ipv4: 0,
		bound_ipv6: 0,
		bound_tcp: 0,
		bound_udp: 0,
		wan_rx_bytes: 0,
		wan_rx_pkts: 0,
		wan_tx_bytes: 0,
		wan_tx_pkts: 0,
		lan_rx_bytes: 0,
		lan_rx_pkts: 0,
		lan_tx_bytes: 0,
		lan_tx_pkts: 0,
		sw_pkts: 0,
		smp: read_smp_and_irqs()
	};

	let cfg_txt = readfile('/sys/kernel/debug/ppe/config');

	if (cfg_txt) {
		ppe.available = true;
		ppe.num_ppe = (index(cfg_txt, 'ppe1_table_cfg:') >= 0) ? 2 : 1;
		ppe.sram_max = ppe.num_ppe * 8192;

		let im = match(cfg_txt, /ppe_initialized:\s*(\d+)/);

		if (im)
			ppe.initialized = (+im[1]) != 0;
	}

	let rate_txt = readfile('/sys/kernel/debug/ppe/bind_rate');

	if (rate_txt) {
		let rm = match(rate_txt, /ppe0:\s*l2b=(\d+)\s+l3=(\d+)/);

		if (rm) {
			ppe.bind_rate_l2b = +rm[1];
			ppe.bind_rate_l3 = +rm[2];
		}
	}

	let fs = read_flow_stats(uptime_sec);

	ppe.flows_total = fs.flows_total;
	ppe.flows_bound = fs.flows_bound;
	ppe.flows_sw_offload = fs.flows_sw_offload;
	ppe.bound_ipv4 = fs.bound_ipv4;
	ppe.bound_ipv6 = fs.bound_ipv6;
	ppe.bound_tcp = fs.bound_tcp;
	ppe.bound_udp = fs.bound_udp;

	for (let p in ports) {
		if (p.is_pon) {
			ppe.wan_rx_bytes += p.rx_bytes;
			ppe.wan_rx_pkts += p.rx_pkts;
			ppe.wan_tx_bytes += p.tx_bytes;
			ppe.wan_tx_pkts += p.tx_pkts;
		} else {
			ppe.lan_rx_bytes += p.rx_bytes;
			ppe.lan_rx_pkts += p.rx_pkts;
			ppe.lan_tx_bytes += p.tx_bytes;
			ppe.lan_tx_pkts += p.tx_pkts;
		}
	}

	let br_rx = read_num('/sys/class/net/br-lan/statistics/rx_packets') || 0;
	let br_tx = read_num('/sys/class/net/br-lan/statistics/tx_packets') || 0;

	ppe.sw_pkts = br_rx + br_tx;

	return ppe;
}

function read_tx_stats(phy) {
	let res = {
		msdu_total: 0,
		ba_miss: 0
	};
	let txt = readfile('/sys/kernel/debug/ieee80211/' + phy + '/mt76/tx_stats');

	if (!txt)
		return res;

	for (let line in split(txt, '\n')) {
		let m = match(line, /AMSDU pack count of (\d+) MSDU in TXD:\s+(\d+)/);

		if (m) {
			res.msdu_total += (+m[1]) * (+m[2]);
			continue;
		}

		let bm = match(line, /BA miss count:\s*(\d+)/);

		if (bm)
			res.ba_miss = +bm[1];
	}

	return res;
}

function read_wifi_hw() {
	let num_cores = read_num('/sys/bus/platform/drivers/airoha-npu/1e900000.npu/num_cores');
	let npu_clk_hz = read_num('/sys/kernel/debug/clk/npu/clk_rate');

	let wh = {
		npu_cores: (num_cores != null && num_cores > 0) ? num_cores : 8,
		npu_mhz: (npu_clk_hz != null && npu_clk_hz > 0) ? int(npu_clk_hz / 1000000.0 + 0.5) : 800,
		npu_rx: {
			available: false,
			started: false,
			direct: false,
			model: 0,
			port: 0,
			ppe_learn: 0,
			band0: { interrupts: 0, packets: 0, errors: 0, size: 512 },
			band1: { interrupts: 0, packets: 0, errors: 0, size: 512 }
		},
		wed: {
			available: false,
			active: false,
			index: 1,
			ctrl: '',
			glo_cfg: '',
			rings: []
		},
		band0_tx_msdu: 0,
		band0_ba_miss: 0,
		band1_tx_msdu: 0,
		band1_ba_miss: 0
	};

	let npu_txt = read_first_text([
		'/sys/kernel/debug/ieee80211/phy1/mt76/npu_rx',
		'/sys/kernel/debug/ieee80211/phy0/mt76/npu_rx'
	]);

	if (npu_txt) {
		wh.npu_rx.available = true;

		for (let line in split(npu_txt, '\n')) {
			let m;

			if ((m = match(line, /^started:\s*(\d+)/))) {
				wh.npu_rx.started = (+m[1]) != 0;
			} else if ((m = match(line, /^direct:\s*(\d+)/))) {
				wh.npu_rx.direct = (+m[1]) != 0;
			} else if ((m = match(line, /^model:\s*(\d+)/))) {
				wh.npu_rx.model = +m[1];
			} else if ((m = match(line, /^port:\s*(\d+)/))) {
				wh.npu_rx.port = +m[1];
			} else if ((m = match(line, /^ppe_learn:\s*(\d+)/))) {
				wh.npu_rx.ppe_learn = +m[1];
			} else if ((m = match(line, /^(band[01]):\s+channel=\d+\s+irq=\d+\s+interrupts=(\d+)\s+descriptors=\d+\s+packets=(\d+)/))) {
				wh.npu_rx[m[1]].interrupts = +m[2];
				wh.npu_rx[m[1]].packets = +m[3];
			} else if ((m = match(line, /^(band[01]):\s+napi_polls=\d+\s+budget_full=\d+\s+max_batch=\d+\s+invalid_desc=(\d+)\s+alloc_fail=(\d+)\s+short_frame=(\d+)/))) {
				wh.npu_rx[m[1]].errors = (+m[2]) + (+m[3]) + (+m[4]);
			} else if ((m = match(line, /^(band[01]):\s+host_ring_head=\d+\s+producer=\d+\s+consumer=\d+\s+size=(\d+)/))) {
				wh.npu_rx[m[1]].size = +m[2];
			}
		}
	}

	let wed_idx = 1;
	let wed_txt = readfile('/sys/kernel/debug/wed1/txinfo');

	if (!wed_txt || trim(wed_txt) == '') {
		wed_idx = 0;
		wed_txt = readfile('/sys/kernel/debug/wed0/txinfo');
	}

	if (wed_txt && index(wed_txt, 'WED_GLO_CFG') >= 0) {
		wh.wed.available = true;
		wh.wed.active = true;
		wh.wed.index = wed_idx;

		for (let line in split(wed_txt, '\n')) {
			let m;

			if ((m = match(line, /^WED_CTRL\s+([0-9a-fA-F]+)/))) {
				wh.wed.ctrl = '0x' + lc(m[1]);
			} else if ((m = match(line, /^WED_GLO_CFG\s+([0-9a-fA-F]+)/))) {
				wh.wed.glo_cfg = '0x' + lc(m[1]);
			} else if ((m = match(line, /^\s*(\d+)\s+WED_TX\s+\S+\s+(\d+)\s+(\d+)\s+(\d+)/))) {
				push(wh.wed.rings, {
					id: +m[1],
					count: +m[2],
					cpu_idx: +m[3],
					dma_idx: +m[4]
				});
			}
		}
	}

	let tx0 = read_tx_stats('phy0');
	let tx1 = read_tx_stats('phy1');

	wh.band0_tx_msdu = tx0.msdu_total;
	wh.band0_ba_miss = tx0.ba_miss;
	wh.band1_tx_msdu = tx1.msdu_total;
	wh.band1_ba_miss = tx1.ba_miss;

	return wh;
}

function read_port(name, is_pon) {
	let base = '/sys/class/net/' + name;

	if (!access(base, 'r'))
		return null;

	let operstate = read_text(base + '/operstate') || 'unknown';
	let carrier = read_num(base + '/carrier');
	let speed = read_num(base + '/speed');
	let duplex = read_text(base + '/duplex') || '';
	let rx_bytes = read_num(base + '/statistics/rx_bytes') || 0;
	let tx_bytes = read_num(base + '/statistics/tx_bytes') || 0;
	let rx_pkts = read_num(base + '/statistics/rx_packets') || 0;
	let tx_pkts = read_num(base + '/statistics/tx_packets') || 0;
	let rx_dropped = read_num(base + '/statistics/rx_dropped') || 0;
	let tx_dropped = read_num(base + '/statistics/tx_dropped') || 0;
	let phy_id = lc(read_text(base + '/phydev/phy_id') || '');

	return {
		name: name,
		is_pon: is_pon,
		is_en8811h: (phy_id == '0x03a2a411'),
		operstate: operstate,
		carrier: carrier == 1,
		speed: speed != null ? speed : -1,
		duplex: duplex,
		rx_bytes: rx_bytes,
		tx_bytes: tx_bytes,
		rx_pkts: rx_pkts,
		tx_pkts: tx_pkts,
		rx_dropped: rx_dropped,
		tx_dropped: tx_dropped
	};
}

function read_ports() {
	let ports = [];
	let seen = {};
	let defaults = [ 'pon0', 'lan1', 'lan2', 'lan3', 'lan4' ];

	for (let name in defaults) {
		let p = read_port(name, name == 'pon0');

		if (p) {
			push(ports, p);
			seen[name] = true;
		}
	}

	let entries = lsdir('/sys/class/net') || [];
	let extra = [];

	for (let entry in entries) {
		if (!seen[entry] && match(entry, /^lan\d+$/))
			push(extra, entry);
	}

	sort(extra);

	for (let name in extra) {
		let p = read_port(name, false);

		if (p)
			push(ports, p);
	}

	return ports;
}

const methods = {
	status: {
		call: function() {
			let uptime = read_uptime();
			let ports = read_ports();

			return {
				uptime: uptime,
				cpu: read_cpu(),
				memory: read_memory(),
				optical: read_optical(),
				ppe: read_ppe(ports, uptime),
				wifi_hw: read_wifi_hw(),
				ports: ports
			};
		}
	}
};

return { 'luci.an7581-hw': methods };
