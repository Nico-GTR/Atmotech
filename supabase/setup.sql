-- =====================================================================
--  Atmotech - Supabase database (fresh install, firmware 1.2.x)
--  Paste into Supabase > SQL Editor > New query > Run.
--  Safe to run again: it never deletes measurements.
--
--  BEFORE RUNNING: replace CHANGE_ME_WRITE_KEY below with the same random
--  string as ATMOTECH_WRITE_KEY in firmware/include/secrets.h.
-- =====================================================================

-- 1. Measurements: one row per minute and per station
create table if not exists public.measurements (
  id            bigint generated always as identity primary key,
  ts            timestamptz not null default now(),
  station       text not null,          -- unique id, e.g. atmotech-a1b2c3 (from the ESP32 MAC)
  name          text,                   -- name chosen in the WiFi portal
  temp          real,                   -- degC, corrected for self-heating
  hum           real,                   -- % RH, corrected
  press         real,                   -- hPa, absolute pressure
  press_sl      real,                   -- hPa, reduced to sea level
  air_idx       real,                   -- air index, 100 = reference (clean) air
  air_v         real,                   -- MQ135 AO voltage (V)
  sound_avg     real,                   -- mean sound level (raw ADC units)
  sound_max     integer,                -- loudest 250 ms window of the minute
  motion_count  integer,                -- PIR detections during the minute
  last_motion_s integer,                -- seconds since the last motion
  rssi          integer,                -- WiFi signal (dBm)
  uptime_s      bigint,                 -- seconds since boot
  fw            text,                   -- firmware version
  temp_raw      real,                   -- raw BME280 temperature (before correction)
  hum_raw       real,                   -- raw humidity
  air_rs        real,                   -- MQ135 relative resistance, T/H compensated
  air_r0        real,                   -- clean-air reference in use (same unit)
  sound_floor   real,                   -- room noise floor
  sound_events  integer,                -- loud noises during the minute (250 ms windows)
  reset_reason  text,                   -- cause of the last boot
  heap_min      integer,                -- lowest free heap (bytes)
  stack_min     integer                 -- lowest free stack of the main task (bytes)
);

create index if not exists measurements_station_ts on public.measurements (station, ts desc);
create index if not exists measurements_ts on public.measurements (ts desc);

-- 2. Access rules: anyone can READ (the website is public),
--    only the station (which sends the x-atmotech-key header) can WRITE.
alter table public.measurements enable row level security;

grant usage on schema public to anon, authenticated;
grant select, insert on public.measurements to anon, authenticated;

drop policy if exists "public read" on public.measurements;
create policy "public read" on public.measurements
  for select to anon, authenticated
  using (true);

drop policy if exists "station write" on public.measurements;
create policy "station write" on public.measurements
  for insert to anon, authenticated
  with check (
    (nullif(current_setting('request.headers', true), '')::json ->> 'x-atmotech-key')
      = 'CHANGE_ME_WRITE_KEY'   -- same value as ATMOTECH_WRITE_KEY (firmware/include/secrets.h)
  );

-- 3. Remote settings: the station reads its row every hour.
--    An empty cell (NULL) = the station keeps its own setting.
create table if not exists public.station_config (
  station      text primary key,
  temp_offset  real,      -- manual temperature correction (degC), on top of self-heating
  heat_gain    real,      -- steady-state self-heating of the enclosure (degC)
  heat_tau     real,      -- self-heating time constant (minutes)
  altitude     integer,   -- metres, for sea-level pressure
  night_start  smallint,  -- night start hour (0-23)
  night_end    smallint,  -- night end hour (0-23)
  night_screen text check (night_screen in ('off', 'dim', 'on')),
  night_led    text check (night_led in ('off', 'on')),
  led_level    smallint check (led_level between 0 and 2),  -- 0 off, 1 low, 2 high
  lat          real,      -- position for the outdoor weather on the website (optional)
  lon          real,
  updated_at   timestamptz not null default now()
);

alter table public.station_config enable row level security;
grant select on public.station_config to anon, authenticated;
drop policy if exists "public read" on public.station_config;
create policy "public read" on public.station_config
  for select to anon, authenticated using (true);
-- No write access with the public keys: edit it from the Supabase Table Editor.

create or replace function public.touch_updated_at()
returns trigger language plpgsql set search_path = public as $$
begin
  new.updated_at = now();
  return new;
end $$;
drop trigger if exists station_config_touch on public.station_config;
create trigger station_config_touch before update on public.station_config
  for each row execute function public.touch_updated_at();

-- Example row (the station id is in the 'station' column of measurements):
-- insert into public.station_config (station, heat_gain, heat_tau, altitude, night_start, night_end, night_screen, night_led)
-- values ('atmotech-xxxxxx', 1.4, 15, 0, 22, 6, 'off', 'off')
-- on conflict (station) do nothing;

-- 4. Website charts: averages per time bucket (avoids downloading thousands
--    of rows; the API returns at most 1000 rows per request).
drop function if exists public.series(text, int, int);
create function public.series(p_station text, p_hours int default 24, p_bucket_min int default 5)
returns table (
  t timestamptz, temp real, hum real, press_sl real, air_idx real,
  sound_avg real, sound_max integer, sound_floor real, sound_events integer,
  motions integer, occupancy real, n integer
)
language sql stable
set search_path = public
as $$
  select date_bin(make_interval(mins => greatest(p_bucket_min, 1)), m.ts, timestamptz '2000-01-01 00:00:00+00') as t,
         avg(m.temp)::real, avg(m.hum)::real, avg(m.press_sl)::real, avg(m.air_idx)::real,
         avg(m.sound_avg)::real, max(m.sound_max), avg(m.sound_floor)::real, sum(m.sound_events)::integer,
         sum(m.motion_count)::integer, avg((m.motion_count > 0)::int)::real, count(*)::integer
  from public.measurements m
  where m.station = p_station
    and m.ts > now() - make_interval(hours => least(greatest(p_hours, 1), 24 * 366))
  group by 1
  order by 1
$$;

-- 5. Active stations (last 30 days)
create or replace function public.stations()
returns table (station text, name text, last_ts timestamptz)
language sql stable
set search_path = public
as $$
  select distinct on (m.station) m.station, m.name, m.ts
  from public.measurements m
  where m.ts > now() - interval '30 days'
  order by m.station, m.ts desc
$$;

-- 6. Detected window openings: temperature drop of at least 0.4 degC in 10 minutes
create or replace function public.window_events(p_station text, p_hours int default 168)
returns table (t_start timestamptz, t_end timestamptz, temp_drop real, air_drop real)
language sql stable
set search_path = public
as $$
  with m as (
    select ts, coalesce(temp_raw, temp) as tt, air_v,
           lag(coalesce(temp_raw, temp), 10) over (order by ts) as t10,
           lag(ts, 10) over (order by ts) as ts10,
           lag(air_v, 10) over (order by ts) as a10
    from measurements
    where station = p_station
      and ts > now() - make_interval(hours => least(greatest(p_hours, 1), 24 * 366)) - interval '15 minutes'
  ), f as (
    select ts, ts10, t10 - tt as dt, a10 - air_v as da
    from m
    where t10 is not null and ts - ts10 < interval '15 minutes' and t10 - tt >= 0.4
  ), g as (
    select f.*, case when lag(ts) over (order by ts) is null
                       or ts - lag(ts) over (order by ts) > interval '20 minutes' then 1 else 0 end as newgrp
    from f
  ), h as (
    select g.*, sum(newgrp) over (order by ts) as grp from g
  )
  select min(ts10), max(ts), max(dt)::real, max(da)::real
  from h
  group by grp
  order by 1
$$;

-- 7. Station reboots (with their cause)
create or replace function public.reboots(p_station text, p_hours int default 168)
returns table (boot_at timestamptz, uptime_before bigint, reason text, fw text)
language sql stable
set search_path = public
as $$
  select ts - make_interval(secs => uptime_s), prev_up, reset_reason, fw
  from (
    select ts, uptime_s, reset_reason, fw, lag(uptime_s) over (order by ts) as prev_up
    from measurements
    where station = p_station
      and ts > now() - make_interval(hours => least(greatest(p_hours, 1), 24 * 366))
  ) x
  where prev_up is not null and uptime_s < prev_up
  order by 1 desc
$$;

grant execute on function public.series(text, int, int) to anon, authenticated;
grant execute on function public.stations() to anon, authenticated;
grant execute on function public.window_events(text, int) to anon, authenticated;
grant execute on function public.reboots(text, int) to anon, authenticated;

-- 8. (Optional) Housekeeping: delete measurements older than 2 years.
--    One station = ~0.5 million rows per year (~100 MB); the free plan
--    offers 500 MB, so nothing to do for several years.
-- delete from public.measurements where ts < now() - interval '2 years';
