package boundary

import (
	"strings"
	"sync/atomic"
)

// trieNode Trie 节点
type trieNode struct {
	children map[rune]*trieNode
	keyword  string // 完整关键词，只有叶子或命中结束节点才设
}

// Trie 关键词匹配树
type Trie struct {
	root *trieNode
}

// NewTrie 构造空 Trie
func NewTrie() *Trie {
	return &Trie{root: &trieNode{children: make(map[rune]*trieNode)}}
}

// Add 插入一个关键词
func (t *Trie) Add(keyword string) {
	if keyword == "" {
		return
	}
	node := t.root
	for _, r := range keyword {
		child, ok := node.children[r]
		if !ok {
			child = &trieNode{children: make(map[rune]*trieNode)}
			node.children[r] = child
		}
		node = child
	}
	node.keyword = keyword
}

// Scan O(n) 扫描 text，返回所有命中的关键词（去重，按出现顺序）
func (t *Trie) Scan(text string) []string {
	if t == nil || t.root == nil || text == "" {
		return nil
	}
	var hits []string
	seen := make(map[string]struct{})
	runes := []rune(text)
	for i := 0; i < len(runes); i++ {
		node := t.root
		for j := i; j < len(runes); j++ {
			child, ok := node.children[runes[j]]
			if !ok {
				break
			}
			node = child
			if node.keyword != "" {
				if _, dup := seen[node.keyword]; !dup {
					seen[node.keyword] = struct{}{}
					hits = append(hits, node.keyword)
				}
			}
		}
	}
	return hits
}

// ProhibitedTrieStore 越权词库热替换存储
// 通过 atomic.Value 原子替换整个 Trie，读端无锁。
type ProhibitedTrieStore struct {
	v atomic.Value // 存 *Trie
}

// NewProhibitedTrieStore 初始化空 Trie store
func NewProhibitedTrieStore() *ProhibitedTrieStore {
	s := &ProhibitedTrieStore{}
	s.v.Store(NewTrie())
	return s
}

// Load 读取当前 Trie（无锁）
func (s *ProhibitedTrieStore) Load() *Trie {
	if s == nil {
		return nil
	}
	if t, ok := s.v.Load().(*Trie); ok {
		return t
	}
	return nil
}

// Reload 根据关键词列表重建 Trie 并原子替换
func (s *ProhibitedTrieStore) Reload(keywords []string) {
	t := NewTrie()
	for _, kw := range keywords {
		kw = strings.TrimSpace(kw)
		if kw != "" {
			t.Add(kw)
		}
	}
	s.v.Store(t)
}
